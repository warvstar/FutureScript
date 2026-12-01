#!/usr/bin/env python3
"""Build and test fut.   python3 build.py [build | debug | wasm [--threads] | test [--debug | --wasm | --wasm-mt] [NAME...] | tsan [N] [NAME...] | fuzz [N] | gpu [--check] | clean]"""
import hashlib, os, random, re, shutil, subprocess, sys, time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parent
OUT = ROOT / "build" / "fut"
FLAGS = ["-std=c++23", "-ffp-contract=off", "-Wall", "-Wextra", "-Wno-unused-parameter", "-Wno-missing-field-initializers", "-Wno-invalid-offsetof"]


# The WebAssembly build uses Homebrew's LLVM and WASI libc/libc++ (brew install llvm lld wasi-libc wasi-runtimes).
LLVM = Path("/opt/homebrew/opt/llvm/bin/clang++")
WASM_FLAGS = ["--target=wasm32-wasip1", "--sysroot=/opt/homebrew/share/wasi-sysroot", "-fno-exceptions", "-mexception-handling",
              "-mllvm", "-wasm-enable-sjlj"]
WASM_LINK = ["-mexec-model=reactor", "-lsetjmp", "-Wl,--export=__stack_pointer", "-Wl,--export-table", "-Wl,--growable-table",
             "-Wl,-z,stack-size=8388608", "-Wl,--stack-first"]
# The threads build: memory imported and shared (each thread's instance has the same), up to 4 GB. It starts as
# fut.wasm's does, so its areas are where fut.wasm's are (wasm.cpp's layout), and fut_init grows it to 768 MB before
# any thread runs (reserved, touched as used): growing it while threads run is slow to reach the others (sbrk)
WASM_MT_FLAGS = ["--target=wasm32-wasip1-threads", "-pthread", *WASM_FLAGS[1:]]
WASM_MT_LINK = [*WASM_LINK, "-Wl,--import-memory,--shared-memory,--max-memory=4294967296"]
NATIVE_ONLY, WASM_ONLY = {"main.cpp", "jit.cpp", "lsp.cpp", "sys.cpp", "serve.cpp", "fswatch.cpp", "patch.cpp", "run.cpp"}, {"wasm.cpp", "interp.cpp"}
COMPILER = {"compile", "opt", "api", "pkg", "testcache"}  # the compiler's files: not in "fut-abi" (stamp_build)
NOT_NATIVE_RUN = COMPILER | {"main", "lsp"}  # what build/fut-run leaves out (src/run.cpp stands in for it): it neither compiles nor drives
NOT_RUN = COMPILER | {"interp"}  # what fut-run.wasm leaves out (client.cpp stands in for it): it neither compiles nor interprets


def build(debug=False, wasm=False, tsan=False, threads=False):
    """Compile each src/*.cpp to its own object in parallel (only stale ones), then link.
    wasm and threads: fut-mt.wasm, whose isolates run on threads (web workers) over shared memory."""
    kind = ("wasm-mt" if threads else "wasm") if wasm else "debug" if debug else "tsan" if tsan else ""
    out = ROOT / "build" / ("fut-mt.wasm" if threads else "fut.wasm") if wasm else OUT.with_name("fut-" + kind) if kind else OUT
    objdir = ROOT / "build" / ("obj-" + kind if kind else "obj")
    objdir.mkdir(parents=True, exist_ok=True)
    opt = {"wasm": ["-O2", *WASM_FLAGS], "wasm-mt": ["-O2", *WASM_MT_FLAGS], "debug": ["-O1", "-g", "-fsanitize=address,undefined"],
           "tsan": ["-O1", "-g", "-fsanitize=thread"]}.get(kind, ["-O2"])
    cxx = str(LLVM) if wasm else "clang++"
    skip = NATIVE_ONLY if wasm else WASM_ONLY
    stamp, flags = objdir / "flags", " ".join([cxx, *FLAGS, *opt])  # a change of flags rebuilds; an edit to this script does not
    shared = max(p.stat().st_mtime for p in (ROOT / "src").glob("*.h"))
    fresh = stamp.exists() and stamp.read_text() == flags
    objs = [(c, objdir / (c.stem + ".o")) for c in sorted((ROOT / "src").glob("*.cpp")) if c.name not in skip | {"client.cpp", "run.cpp"}]
    if not wasm:  # the sources' stamp, which a native patch carries (src/patch.cpp): fut and fut-run take each other's
        objs.append(native_stamp(objdir, kind))
    deps = {"opt": ROOT / "src" / "compile.cpp"}  # opt.cpp includes compile.cpp
    newest = lambda c: max(c.stat().st_mtime, deps[c.stem].stat().st_mtime if c.stem in deps else 0)
    stale = [(c, o) for c, o in objs if not fresh or not o.exists() or o.stat().st_mtime < max(shared, newest(c))]

    def cc(job):
        print(("wasm " if wasm else "") + "clang++", job[0].name, flush=True)
        return subprocess.run([cxx, *FLAGS, *opt, "-c", str(job[0]), "-o", str(job[1])]).returncode
    with ThreadPoolExecutor(len(stale) or 1) as ex:
        if any(list(ex.map(cc, stale))):
            sys.exit(1)
    stamp.write_text(flags)
    if stale or not out.exists():
        link = (WASM_MT_LINK if threads else WASM_LINK) if wasm else []  # (libcurl, CoreServices and the Objective-C runtime are loaded when first used: sys.cpp, fswatch.cpp, gfx.cpp)
        subprocess.run([cxx, *(o for o in opt if o not in ("-mllvm", "-wasm-enable-sjlj")), *(str(o) for _, o in objs), *link, "-o", str(out)], check=True)
        if wasm:
            stamp_build(out, threads)
    if kind == "wasm":
        small(objs, cc, shared)
        client(objs, cc, objdir, opt)
    if not wasm:
        native_run(objs, cc, objdir, opt, out)
    return out


def native_stamp(objdir, kind):
    """objdir/stamp.cpp: futStamp, a hash of every source file and the build's kind. A native patch says which it was
    made by, and a binary runs only its own stamp's (fut and fut-run, linked from the same objects)."""
    h = hashlib.sha256(kind.encode())
    for f in sorted((ROOT / "src").iterdir()):
        if f.suffix in (".h", ".cpp"):
            h.update(f.name.encode() + b"\0" + f.read_bytes())
    src = objdir / "stamp.cpp"
    text = f'extern const char futStamp[] = "{h.hexdigest()[:24]}";\n'
    if not src.exists() or src.read_text() != text:
        src.write_text(text)
    return src, objdir / "stamp.o"


def native_run(objs, cc, objdir, opt, out):
    """build/fut-run (fut-run-debug, ...): the native fut without its compiler or driver, which runs a patch (src/run.cpp,
    src/patch.cpp): an app's binary (fut bundle)."""
    src, obj, run = ROOT / "src" / "run.cpp", objdir / "run.o", out.with_name(out.name.replace("fut", "fut-run", 1))
    if not obj.exists() or obj.stat().st_mtime < max([src.stat().st_mtime] + [p.stat().st_mtime for p in (ROOT / "src").glob("*.h")]):
        if cc((src, obj)):
            sys.exit(1)
    keep = [o for c, o in objs if c.stem not in NOT_NATIVE_RUN] + [obj]
    if run.exists() and run.stat().st_mtime >= max(o.stat().st_mtime for o in keep):
        return
    subprocess.run(["clang++", *opt, *(str(o) for o in keep), "-o", str(run)], check=True)


def client(objs, cc, objdir, opt):
    """fut-run.wasm: fut.wasm without its compiler or interpreter, for a client that only applies a server's patches and
    runs their modules (tools/wasm-reloc). The same objects, but those files, and src/client.cpp in their place."""
    src, obj, out = ROOT / "src" / "client.cpp", objdir / "client.o", ROOT / "build" / "fut-run.wasm"
    if not obj.exists() or obj.stat().st_mtime < max([src.stat().st_mtime] + [p.stat().st_mtime for p in (ROOT / "src").glob("*.h")]):
        if cc((src, obj)):
            sys.exit(1)
    keep = [o for c, o in objs if c.stem not in NOT_RUN] + [obj]
    # (and the sources its fut-abi stamp hashes: interp.cpp's, which it doesn't link, too)
    if out.exists() and out.stat().st_mtime >= max([o.stat().st_mtime for o in keep] + [f.stat().st_mtime for f in abi_sources()]):
        return
    subprocess.run([str(LLVM), *(o for o in opt if o not in ("-mllvm", "-wasm-enable-sjlj")), *(str(o) for o in keep), *WASM_LINK, "-o", str(out)], check=True)
    stamp_build(out)


# fut-small.wasm (web/site.mjs's): the compiler's files for size (-Oz), the runtime's as fut.wasm has them. A third
# smaller (1.4 MB -> 0.9 MB, 365 -> 280 KB compressed), as fast at run time; a compile takes about a third longer.
RUNTIME = {"rt", "gc", "jsval", "wasm", "buffer", "isolate", "txn", "fmath", "fuel", "interp", "effects"}
def small(objs, cc, shared):
    objdir, out = ROOT / "build" / "obj-wasm-small", ROOT / "build" / "fut-small.wasm"
    objdir.mkdir(parents=True, exist_ok=True)
    opt = ["-Oz", *WASM_FLAGS]
    stamp, flags = objdir / "flags", " ".join([str(LLVM), *FLAGS, *opt])
    fresh = stamp.exists() and stamp.read_text() == flags
    cold = [(c, objdir / (c.stem + ".o")) for c, _ in objs if c.stem not in RUNTIME]
    stale = [(c, o) for c, o in cold if not fresh or not o.exists() or o.stat().st_mtime < max(shared, c.stat().st_mtime)]

    def ccz(job):
        print("wasm -Oz clang++", job[0].name, flush=True)
        return subprocess.run([str(LLVM), *FLAGS, *opt, "-c", str(job[0]), "-o", str(job[1])]).returncode
    with ThreadPoolExecutor(len(stale) or 1) as ex:
        if any(list(ex.map(ccz, stale))):
            sys.exit(1)
    stamp.write_text(flags)
    hot = [o for c, o in objs if c.stem in RUNTIME]  # first: an inline function both kinds define is linked from these
    newest = max(o.stat().st_mtime for o in hot + [o for _, o in cold])
    if out.exists() and out.stat().st_mtime >= newest:
        return
    subprocess.run([str(LLVM), "-O2", *(o for o in WASM_FLAGS if o not in ("-mllvm", "-wasm-enable-sjlj")),
                    *(str(o) for o in hot + [o for _, o in cold]), *WASM_LINK, "-o", str(out)], check=True)
    stamp_build(out)


def abi_sources():  # what a "fut-abi" stamp hashes (stamp_build)
    return [f for f in sorted((ROOT / "src").iterdir())
            if f.suffix == ".h" or (f.suffix == ".cpp" and f.stem not in COMPILER and f.name not in NATIVE_ONLY | {"client.cpp"})]


def stamp_build(path, threads=False):
    """Custom sections: "fut-build", a hash of the module as linked, and "fut-abi", a hash of what a patch depends on:
    the runtime's sources (headers, and every file but the compiler's) and whether memory is shared. fut.wasm and
    fut-run.wasm from the same sources share it, so one's patches apply in the other; a patch made under another is
    refused by name (web/fut.js), rather than failing somewhere in its state."""
    import hashlib
    b = path.read_bytes()
    leb = lambda n: bytes([(n >> 7 * i & 0x7f) | (0x80 if n >> 7 * (i + 1) else 0) for i in range(max(1, (n.bit_length() + 6) // 7))])
    abi = hashlib.sha256(b"threads" if threads else b"one thread")
    for f in abi_sources():
        abi.update(f.name.encode() + b"\0" + f.read_bytes())
    out = b
    for name, text in ((b"fut-build", hashlib.sha256(b).hexdigest()[:16].encode()), (b"fut-abi", abi.hexdigest()[:16].encode())):
        body = leb(len(name)) + name + text
        out += b"\0" + leb(len(body)) + body
    path.write_bytes(out)


def runner(exe):
    """The command that runs a fut program: the native binary, or the WebAssembly build under Node."""
    return [str(exe)] if exe.suffix != ".wasm" else ["env", f"FUT_WASM={exe}", "node", str(ROOT / "web" / "run.mjs")]


def run_tests(*argv):
    """The test run itself is fut's (tools/run-tests.fut), run by the native build: the job list, the parallel runner,
    timeouts and retries. This file only builds what it tests."""
    return subprocess.run([str(build()), str(ROOT / "tools" / "run-tests.fut"), *map(str, argv)]).returncode



def fuzz(exe, n=300, seed=None):
    """Mutate the test programs and run them under ASan/UBSan. Errors are fine; crashes and sanitizer reports are not."""
    rng = random.Random(seed if seed is not None else time.time_ns())
    corpus = [p.read_text() for p in sorted((ROOT / "tests").glob("*.fut")) + sorted((ROOT / "tests" / "specs").rglob("*.fut"))
              + sorted((ROOT / "examples").glob("*.fut"))]
    corpus = [c for c in corpus if not any(w in c for w in ("window(", "extern", "run(", "exec", "writeFile", "fetch"))]  # no windows; C calls are unchecked; no child processes, files or network
    toks = ["(", ")", "{", "}", "[", "]", ",", ".", ":", "=", "+=", "-", "*", "/", "%", "==", "<", "&&", "!", "..", "\"",
            "\"{x}\"", "fn", "var", "class", "if", "else", "while", "for", "in", "return", "break", "self", "super", "nil",
            "1", "0", "-1", "x", "f", "fn(a) { return a }", "{a: 1}", "\n"]
    crashes = ROOT / "build" / "crashes"
    crashes.mkdir(parents=True, exist_ok=True)
    env = dict(os.environ, ASAN_OPTIONS="detect_leaks=0", UBSAN_OPTIONS="print_stacktrace=1")

    def mutate(src):
        for _ in range(rng.randint(1, 4)):
            i, j = sorted(rng.randrange(len(src) + 1) for _ in range(2))
            src = rng.choice([lambda: src[:i] + src[j:j + (j - i) % 40], lambda: src[:i] + rng.choice(toks) + src[i:],
                              lambda: src[:i] + src[i:j][:60] + src[i:]])()
        return src

    cases = [mutate(rng.choice(corpus)) for _ in range(n)]

    def one(k):
        f = ROOT / "build" / f"fuzz{k % 64}.fut"
        f.write_text(cases[k])
        try:
            spec = 'test "' in cases[k]  # a spec's test bodies only compile under `fut test` (each test in its own process)
            r = subprocess.run([*runner(exe), *(["test", "--timeout", "1"] if spec else []), str(f)], capture_output=True, text=True, timeout=3, env=env)
        except subprocess.TimeoutExpired:
            return None
        bad = (r.returncode < 0 or "Sanitizer" in r.stderr or re.search(r"\.(cpp|h):\d+:\d+: runtime error", r.stderr)
               or "the test process crashed" in r.stdout)
        if bad:
            (crashes / f"crash{k}.fut").write_text(cases[k])
            return f"case {k}: rc={r.returncode}\n{r.stderr[-1500:]}"
    with ThreadPoolExecutor(os.cpu_count() or 8) as ex:
        bad = [b for b in ex.map(one, range(n)) if b]
    for b in bad[:3]:
        print(b)
    print(f"fuzz: {n} cases, {len(bad)} crashes" + (f" (saved to {crashes})" if bad else ""))
    return len(bad)


# std/gpu's native library: a flat C API over Dawn (Google's WebGPU), from a pinned prebuilt release
DAWN_URL = ("https://github.com/google/dawn/releases/download/v20261125.181839/"
            "Dawn-ee1f8a3036637fffb80b86eae3eb9921b2c66aff-macos-latest-Release.tar.gz")
DAWN_SHA256 = "41bfeff500d0273d3de0873db639535aebbf087c99dff252d132a51098b2f071"
DAWN = ROOT / "build" / "dawn" / "Dawn-ee1f8a3036637fffb80b86eae3eb9921b2c66aff-macos-latest-Release"
GPU_FRAMEWORKS = ["Metal", "QuartzCore", "IOSurface", "Foundation", "IOKit", "CoreFoundation", "CoreGraphics"]


def dawn():
    """The Dawn release in build/dawn/: downloaded (and its sha256 checked) and extracted if missing."""
    if (DAWN / "lib" / "libwebgpu_dawn.a").exists():
        return DAWN
    import hashlib, tarfile, urllib.request
    tgz = DAWN.with_name(DAWN.name + ".tar.gz")
    tgz.parent.mkdir(parents=True, exist_ok=True)
    if not tgz.exists() or hashlib.sha256(tgz.read_bytes()).hexdigest() != DAWN_SHA256:
        print("downloading", DAWN_URL, flush=True)
        part = tgz.with_suffix(".part")
        try:
            with urllib.request.urlopen(DAWN_URL) as r, open(part, "wb") as f:
                shutil.copyfileobj(r, f)
        except urllib.error.URLError as e:  # e.g. python.org's Python without its certificates: the system's curl has them
            print(f"urllib: {e.reason}; trying curl", flush=True)
            subprocess.run(["curl", "-fL", "--retry", "2", "-o", str(part), DAWN_URL], check=True)
        got = hashlib.sha256(part.read_bytes()).hexdigest()
        if got != DAWN_SHA256:
            part.unlink()
            sys.exit(f"{DAWN_URL}: sha256 {got}, expected {DAWN_SHA256}")
        part.rename(tgz)
    with tarfile.open(tgz) as t:
        t.extractall(DAWN.parent, filter="data")
    return DAWN


def gpu(check=False):
    """build/libfutgpu_dawn.dylib from std/gpu/futgpu.cpp and Dawn, and build/libfutgpu.dylib, which std/gpu binds and
    which loads the first on its first call (std/gpu/futgpu_lazy.c: `fut test` forks, and only a process that hasn't
    loaded Dawn may). Only what is stale. check: build and run the headless smoke test (std/gpu/futgpu_check.c)."""
    d, src = dawn(), ROOT / "std" / "gpu" / "futgpu.cpp"
    real, lazy = ROOT / "build" / "libfutgpu_dawn.dylib", ROOT / "std" / "gpu" / "futgpu_lazy.c"
    lib = ROOT / "build" / "libfutgpu.dylib"
    if not real.exists() or real.stat().st_mtime < max(src.stat().st_mtime, (d / "lib" / "libwebgpu_dawn.a").stat().st_mtime):
        print("clang++ futgpu.cpp", flush=True)
        subprocess.run(["clang++", *FLAGS, "-O2", "-fvisibility=hidden", "-dynamiclib", "-I", str(d / "include"), str(src),
                        str(d / "lib" / "libwebgpu_dawn.a"), *(a for f in GPU_FRAMEWORKS for a in ("-framework", f)), "-lobjc",
                        "-Wl,-exported_symbol,_fg_*", "-Wl,-dead_strip", "-install_name", "@rpath/libfutgpu_dawn.dylib", "-o", str(real)],
                       check=True)
    if not lib.exists() or lib.stat().st_mtime < lazy.stat().st_mtime:
        print("clang futgpu_lazy.c", flush=True)
        subprocess.run(["clang", "-std=c11", "-Wall", "-O2", "-fvisibility=hidden", "-dynamiclib", str(lazy),
                        "-install_name", "@rpath/libfutgpu.dylib", "-o", str(lib)], check=True)
    if check:
        exe = ROOT / "build" / "futgpu_check"
        subprocess.run(["clang", "-std=c11", "-Wall", "-Wextra", "-O1", str(ROOT / "std" / "gpu" / "futgpu_check.c"), str(lib),
                        "-Wl,-rpath," + str(lib.parent), "-o", str(exe)], check=True)
        return subprocess.run([str(exe)]).returncode
    return 0


def install(where=None):
    """Build, then link <where>/fut (default ~/.local/bin) to build/fut. A link, not a copy: each rebuild is what
    runs, and fut finds std/ (and web/) beside the binary's real path."""
    exe = build()
    d = Path(where).expanduser() if where else Path.home() / ".local" / "bin"
    d.mkdir(parents=True, exist_ok=True)
    link = d / "fut"
    if link.exists() and not link.is_symlink():
        sys.exit(f"{link} exists and is not a link; remove it first")
    if link.is_symlink():
        link.unlink()
    link.symlink_to(exe)
    on = any(Path(p).expanduser().resolve() == d.resolve() for p in os.environ.get("PATH", "").split(os.pathsep) if p)
    print(f"{link} -> {exe}" + ("" if on else f"\n{d} is not on PATH: add it, e.g. export PATH=\"{d}:$PATH\""))


if __name__ == "__main__":
    cmd = sys.argv[1] if len(sys.argv) > 1 else "build"
    if cmd == "clean":
        subprocess.run(["rm", "-rf", str(ROOT / "build")])
    elif cmd == "test":
        mt = "--wasm-mt" in sys.argv  # the threads build (fut-mt.wasm)
        exe = build("--debug" in sys.argv, "--wasm" in sys.argv or mt, threads=mt)
        sys.exit(1 if run_tests("test", exe, *[a for a in sys.argv[2:] if not a.startswith("--")]) else 0)
    elif cmd == "install":
        install(sys.argv[2] if len(sys.argv) > 2 else None)
    elif cmd == "wasm":
        build(wasm=True, threads="--threads" in sys.argv)
    elif cmd == "ui":
        subprocess.run([sys.executable, ROOT / "std/uisurface/build.py"], check=True)
    elif cmd == "gpu":
        sys.exit(gpu("--check" in sys.argv))
    elif cmd == "tsan":
        n = int(sys.argv[2]) if len(sys.argv) > 2 and sys.argv[2].isdigit() else 4
        sys.exit(1 if run_tests("isolates", build(tsan=True), n, *[a for a in sys.argv[2:] if not a.isdigit()]) else 0)
    elif cmd == "fuzz":
        sys.exit(1 if fuzz(build(True), int(sys.argv[2]) if len(sys.argv) > 2 else 300) else 0)
    else:
        build(cmd == "debug")
