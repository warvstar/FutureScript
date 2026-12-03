// What an x86_64 Linux host gives wika's JIT: the CPU and its vector features, whether the OS keeps the AVX-512
// state, whether code can be mapped and run (RWX, at the fixed address patches use, and W^X through two views of a
// memfd), how many CPUs this process really has (affinity, cgroup quota), and whether 512-bit vectors are wider
// in practice or only in name (throughput, and the clock before and after heavy 512-bit work).
// Serves the report over HTTP on :8080 (a Cloudflare Container); `probe --once` prints it.
#define _GNU_SOURCE
#include <cpuid.h>
#include <errno.h>
#include <immintrin.h>
#include <netinet/in.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static char out[1 << 16];
static size_t n;
#define P(...) (n += (size_t)snprintf(out + n, sizeof out - n, __VA_ARGS__))

static void fileLine(const char* label, const char* path, const char* key) {  // a file's first line (or the one starting with key)
  FILE* f = fopen(path, "r");
  if (!f) { P("%-22s (none: %s)\n", label, strerror(errno)); return; }
  char line[4096];
  while (fgets(line, sizeof line, f))
    if (!key || !strncmp(line, key, strlen(key))) {
      line[strcspn(line, "\n")] = 0;
      P("%-22s %s\n", label, line);
      fclose(f);
      return;
    }
  fclose(f);
  P("%-22s (no %s)\n", label, key ? key : "line");
}

static uint64_t xgetbv0(void) {
  uint32_t a, d;
  __asm__ volatile("xgetbv" : "=a"(a), "=d"(d) : "c"(0));
  return (uint64_t)d << 32 | a;
}
static int bit(uint32_t r, int b) { return (int)(r >> b & 1); }

static int avx512ok;  // the CPU has AVX-512F and the OS saves its state
static void cpu(void) {
  uint32_t a, b, c, d, max;
  __cpuid(0, max, b, c, d);
  char vendor[13];
  memcpy(vendor, &b, 4), memcpy(vendor + 4, &d, 4), memcpy(vendor + 8, &c, 4), vendor[12] = 0;
  char brand[49] = {0};
  for (uint32_t i = 0; i < 3; i++) {
    __cpuid(0x80000002 + i, a, b, c, d);
    memcpy(brand + 16 * i, (uint32_t[]){a, b, c, d}, 16);
  }
  __cpuid(1, a, b, c, d);
  uint32_t fam = (a >> 8 & 15) + (a >> 20 & 0xff), model = (a >> 4 & 15) | (a >> 12 & 0xf0);
  P("%-22s %s, family %#x model %#x stepping %u\n", "cpu", vendor, fam, model, a & 15);
  P("%-22s %s\n", "brand", brand);
  int osxsave = bit(c, 27);
  P("%-22s sse4.1 %d sse4.2 %d popcnt %d avx %d fma %d f16c %d osxsave %d hypervisor %d\n", "leaf 1", bit(c, 19), bit(c, 20),
    bit(c, 23), bit(c, 28), bit(c, 12), bit(c, 29), osxsave, bit(c, 31));
  uint32_t b7 = 0, c7 = 0, d7 = 0, a71 = 0;
  if (max >= 7) {
    __cpuid_count(7, 0, a, b7, c7, d7);
    __cpuid_count(7, 1, a71, b, c, d);
  }
  P("%-22s avx2 %d bmi1 %d bmi2 %d lzcnt/abm see 0x80000001 erms %d\n", "leaf 7", bit(b7, 5), bit(b7, 3), bit(b7, 8), bit(b7, 9));
  P("%-22s f %d dq %d cd %d bw %d vl %d ifma %d vbmi %d vbmi2 %d vnni %d bitalg %d vpopcntdq %d bf16 %d fp16 %d\n", "avx512",
    bit(b7, 16), bit(b7, 17), bit(b7, 28), bit(b7, 30), bit(b7, 31), bit(b7, 21), bit(c7, 1), bit(c7, 6), bit(c7, 11),
    bit(c7, 12), bit(c7, 14), bit(a71, 5), bit(d7, 23));
  P("%-22s avx-vnni %d avx10 %d amx-tile %d\n", "other", bit(a71, 4), bit(d7, 19), bit(d7, 24));
  uint64_t x = osxsave ? xgetbv0() : 0;
  P("%-22s %#llx: sse %d ymm %d opmask %d zmm_hi256 %d hi16_zmm %d\n", "xcr0 (os state)", (unsigned long long)x,
    (int)(x >> 1 & 1), (int)(x >> 2 & 1), (int)(x >> 5 & 1), (int)(x >> 6 & 1), (int)(x >> 7 & 1));
  int avx2ok = bit(b7, 5) && (x & 6) == 6;
  avx512ok = bit(b7, 16) && (x & 0xe6) == 0xe6;
  P("%-22s avx2 %s, avx-512 %s\n", "usable", avx2ok ? "yes" : "no", avx512ok ? "yes" : "no");
}

// ---- executable memory, each test in a child so a fault is a result, not the end of the probe ----
static const uint8_t RET42[] = {0xb8, 0x2a, 0, 0, 0, 0xc3};  // mov eax, 42; ret
static int runIn(uint8_t* exec) { return ((int (*)(void))exec)(); }
static const char* child(int which) {
  pid_t p = fork();
  if (p == 0) {
    uint8_t *w = NULL, *x = NULL;
    if (which == 0 || which == 1) {
      void* at = which == 1 ? (void*)0x300000000000 : NULL;
      int fl = MAP_PRIVATE | MAP_ANONYMOUS | (which == 1 ? MAP_FIXED_NOREPLACE : 0);
      w = x = mmap(at, 1 << 20, PROT_READ | PROT_WRITE | PROT_EXEC, fl, -1, 0);
      if (w == MAP_FAILED) _exit(10 + (errno & 0x7f) % 100);
      if (at && w != at) _exit(9);
    } else {  // W^X: one memfd, a writable view and an executable one
      int fd = memfd_create("jit", MFD_CLOEXEC);
      if (fd < 0 || ftruncate(fd, 1 << 20)) _exit(8);
      w = mmap(NULL, 1 << 20, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
      x = mmap(NULL, 1 << 20, PROT_READ | PROT_EXEC, MAP_SHARED, fd, 0);
      if (w == MAP_FAILED || x == MAP_FAILED) _exit(7);
    }
    memcpy(w, RET42, sizeof RET42);
    __builtin___clear_cache((char*)x, (char*)x + sizeof RET42);
    _exit(runIn(x) == 42 ? 0 : 6);
  }
  int st = 0;
  waitpid(p, &st, 0);
  static char r[64];
  if (WIFSIGNALED(st)) snprintf(r, sizeof r, "no (signal %d)", WTERMSIG(st));
  else if (WEXITSTATUS(st) == 0) snprintf(r, sizeof r, "yes");
  else snprintf(r, sizeof r, "no (exit %d)", WEXITSTATUS(st));
  return r;
}
static void jit(void) {
  P("%-22s %s\n", "rwx mmap runs", child(0));
  P("%-22s %s\n", "rwx at 0x300000000000", child(1));
  P("%-22s %s\n", "w^x memfd views run", child(2));
}

static void cpus(void) {
  cpu_set_t s;
  CPU_ZERO(&s);
  int aff = sched_getaffinity(0, sizeof s, &s) == 0 ? CPU_COUNT(&s) : -1;
  P("%-22s online %ld configured %ld affinity %d\n", "cpus", sysconf(_SC_NPROCESSORS_ONLN), sysconf(_SC_NPROCESSORS_CONF), aff);
  fileLine("cgroup cpu.max", "/sys/fs/cgroup/cpu.max", NULL);
  fileLine("cgroup memory.max", "/sys/fs/cgroup/memory.max", NULL);
  fileLine("meminfo", "/proc/meminfo", "MemTotal");
  fileLine("cpuinfo mhz", "/proc/cpuinfo", "cpu MHz");
  fileLine("cpuinfo flags", "/proc/cpuinfo", "flags");
}

// ---- how wide the vector units really are ----
static double secs(void) {
  struct timespec t;
  clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);  // this thread's CPU time: a fractional vCPU's waits don't count
  return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}
static double ghz(void) {  // 4 dependent adds an iteration: 4 cycles
  uint64_t v = 0, i = 50000000;
  double t = secs();
  __asm__ volatile("1: add $1, %0\n add $1, %0\n add $1, %0\n add $1, %0\n sub $1, %1\n jnz 1b" : "+r"(v), "+r"(i));
  return 4.0 * 50000000 / ((secs() - t) * 1e9);
}
// 8 independent add chains in asm (a compiler folds C ones into one, which times an add's latency, not throughput)
#define CHAINS(R) "vaddps %%" R "8, %%" R "0, %%" R "0\n vaddps %%" R "8, %%" R "1, %%" R "1\n"             \
  "vaddps %%" R "8, %%" R "2, %%" R "2\n vaddps %%" R "8, %%" R "3, %%" R "3\n"                              \
  "vaddps %%" R "8, %%" R "4, %%" R "4\n vaddps %%" R "8, %%" R "5, %%" R "5\n"                              \
  "vaddps %%" R "8, %%" R "6, %%" R "6\n vaddps %%" R "8, %%" R "7, %%" R "7\n"
#define ZERO(R) "vxorps %%" R "0, %%" R "0, %%" R "0\n vxorps %%" R "1, %%" R "1, %%" R "1\n"                 \
  "vxorps %%" R "2, %%" R "2, %%" R "2\n vxorps %%" R "3, %%" R "3, %%" R "3\n"                               \
  "vxorps %%" R "4, %%" R "4, %%" R "4\n vxorps %%" R "5, %%" R "5, %%" R "5\n"                               \
  "vxorps %%" R "6, %%" R "6, %%" R "6\n vxorps %%" R "7, %%" R "7, %%" R "7\n"
#define CLOBBERS "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "cc"
static const float K = 1e-7f;
static volatile float sink;
__attribute__((target("avx2"))) static double adds256(long iters) {
  double t = secs();
  __asm__ volatile(ZERO("ymm") "vbroadcastss %1, %%ymm8\n 1:\n" CHAINS("ymm") "dec %0\n jnz 1b\n vzeroupper"
                   : "+r"(iters) : "m"(K) : CLOBBERS);
  return secs() - t;
}
__attribute__((target("avx512f"))) static double adds512(long iters) {
  double t = secs();
  __asm__ volatile(ZERO("zmm") "vbroadcastss %1, %%zmm8\n 1:\n" CHAINS("zmm") "dec %0\n jnz 1b\n vzeroupper"
                   : "+r"(iters) : "m"(K) : CLOBBERS);
  return secs() - t;
}
__attribute__((target("avx512f"))) static void heavy512(double s) {  // multiplies on zmm: what lowers older Xeons' clocks
  __m512 a = _mm512_set1_ps(1.0000001f), b = a, c = a, d = a, k = _mm512_set1_ps(0.9999999f);
  for (double end = secs() + s; secs() < end;)
    for (int i = 0; i < 100000; i++) a = _mm512_mul_ps(a, k), b = _mm512_mul_ps(b, k), c = _mm512_mul_ps(c, k), d = _mm512_mul_ps(d, k);
  __m512 r = _mm512_add_ps(_mm512_add_ps(a, b), _mm512_add_ps(c, d));
  sink = _mm512_reduce_add_ps(r);
}
static void widths(void) {
  uint32_t a, b, c, d;
  __cpuid_count(7, 0, a, b, c, d);
  if (!bit(b, 5)) return (void)P("%-22s skipped: no avx2\n", "vector adds");
  const long iters = 20000000;  // 8 adds an iteration
  double t256 = adds256(iters);
  P("%-22s ymm %.2f Gflop/s\n", "f32 add throughput", 8.0 * 8 * iters / t256 / 1e9);
  if (!avx512ok) return (void)P("%-22s skipped: avx-512 not usable\n", "zmm");
  double t512 = adds512(iters);
  P("%-22s zmm %.2f Gflop/s (%.2fx ymm: ~1 double-pumped, ~2 full-width)\n", "f32 add throughput", 16.0 * 8 * iters / t512 / 1e9,
    (16.0 / t512) / (8.0 / t256));
  double before = ghz();
  heavy512(0.3);
  double after = ghz();
  P("%-22s %.2f GHz before heavy zmm work, %.2f GHz right after (%.0f%%)\n", "scalar clock", before, after, 100 * after / before);
}

static void report(void) {
  n = 0;
  struct utsname u;
  uname(&u);
  P("%-22s %s %s %s\n", "kernel", u.sysname, u.release, u.machine);
  cpu();
  jit();
  cpus();
  widths();
}

int main(int argc, char** argv) {
  if (argc > 1 && !strcmp(argv[1], "--once")) return report(), fwrite(out, 1, n, stdout), 0;
  int s = socket(AF_INET, SOCK_STREAM, 0), one = 1;
  setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons(8080), .sin_addr.s_addr = htonl(INADDR_ANY)};
  if (bind(s, (struct sockaddr*)&addr, sizeof addr) || listen(s, 16)) return perror("listen"), 1;
  for (;;) {
    int c = accept(s, NULL, NULL);
    if (c < 0) continue;
    char req[4096] = {0};
    ssize_t r = read(c, req, sizeof req - 1);
    const char* body = "ok\n";
    size_t len = 3;
    if (r > 0 && !strstr(req, "GET /health")) report(), body = out, len = n;
    char head[160];
    int h = snprintf(head, sizeof head, "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n", len);
    if (write(c, head, (size_t)h) < 0 || write(c, body, len) < 0) perror("write");
    close(c);
  }
}
