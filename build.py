#!/usr/bin/env python3
"""Build and test wika.   python3 build.py [build | debug | node | wasm [--threads] | test [--debug | --wasm | --wasm-mt] [NAME...] | tsan [N] [NAME...] | fuzz [N [SEED]] | gpu [--check] | clean]"""
import hashlib, os, shutil, subprocess, sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parent
OUT = ROOT / "build" / "wika"
FLAGS = ["-std=c++23", "-ffp-contract=off", "-Wall", "-Wextra", "-Wno-unused-parameter", "-Wno-missing-field-initializers", "-Wno-invalid-offsetof"]


# The WebAssembly build uses Homebrew's LLVM and WASI libc/libc++ (brew install llvm lld wasi-libc wasi-runtimes).
LLVM = Path("/opt/homebrew/opt/llvm/bin/clang++")
WASM_FLAGS = ["--target=wasm32-wasip1", "--sysroot=/opt/homebrew/share/wasi-sysroot", "-fno-exceptions", "-mexception-handling",
              "-mllvm", "-wasm-enable-sjlj"]
WASM_LINK = ["-mexec-model=reactor", "-lsetjmp", "-Wl,--export=__stack_pointer", "-Wl,--export-table", "-Wl,--growable-table",
             "-Wl,-z,stack-size=8388608", "-Wl,--stack-first"]
# The threads build: memory imported and shared (each thread's instance has the same), up to 4 GB. It starts as
# wika.wasm's does, so its areas are where wika.wasm's are (wasm.cpp's layout), and wika_init grows it to 768 MB before
# any thread runs (reserved, touched as used): growing it while threads run is slow to reach the others (sbrk)
WASM_MT_FLAGS = ["--target=wasm32-wasip1-threads", "-pthread", *WASM_FLAGS[1:]]
WASM_MT_LINK = [*WASM_LINK, "-Wl,--import-memory,--shared-memory,--max-memory=4294967296"]
LINUX = sys.platform.startswith("linux")
# WIKA_ARCH=x86_64 (or arm64): the native build for that machine (on a Mac, Rosetta runs x86_64; on Linux, a cross build)
ARCH = os.environ.get("WIKA_ARCH", "")
ARCH_FLAGS = ([f"--target={ARCH}-linux-gnu"] if LINUX else ["-arch", ARCH]) if ARCH else []
X86 = ARCH == "x86_64" or (not ARCH and os.uname().machine == "x86_64")
# Linux: clang with libc++ (the C++23 the sources use), lld, and the system's libcurl. x86_64: frame pointers (the
# runtime walks them: traces, the code a frame returns into), and x86-64-v2, which every x86_64 server has
NATIVE_FLAGS = (["-stdlib=libc++"] if LINUX else []) + ARCH_FLAGS + (["-fno-omit-frame-pointer", "-march=x86-64-v2"] if X86 else [])
NATIVE_LINK = (["-stdlib=libc++", "-fuse-ld=lld", "-lcurl", "-ldl", "-lpthread"] if LINUX else []) + ARCH_FLAGS
NATIVE_ONLY, WASM_ONLY = {"main.cpp", "jit.cpp", "lsp.cpp", "sys.cpp", "serve.cpp", "fswatch.cpp", "patch.cpp", "run.cpp"}, {"wasm.cpp", "interp.cpp"}
COMPILER = {"compile", "opt", "api", "pkg", "testcache"}  # the compiler's files: not in "wika-abi" (stamp_build)
NOT_NATIVE_RUN = COMPILER | {"main", "lsp"}  # what build/wika-run leaves out (src/run.cpp stands in for it): it neither compiles nor drives
NOT_RUN = COMPILER | {"interp"}  # what wika-run.wasm leaves out (client.cpp stands in for it): it neither compiles nor interprets


def build(debug=False, wasm=False, tsan=False, threads=False, node=False):
    """Compile each src/*.cpp to its own object in parallel (only stale ones), then link.
    wasm and threads: wika-mt.wasm, whose isolates run on threads (web workers) over shared memory."""
    kind = "node" if node else ("wasm-mt" if threads else "wasm") if wasm else "debug" if debug else "tsan" if tsan else ""
    out = ROOT / "build" / ("wika-mt.wasm" if threads else "wika.wasm") if wasm else OUT.with_name("wika-" + kind) if kind else OUT
    if node:
        out = out.with_suffix(".node")
    objdir = ROOT / "build" / ("obj-" + kind if kind else "obj")
    objdir.mkdir(parents=True, exist_ok=True)
    opt = {"wasm": ["-O2", *WASM_FLAGS], "wasm-mt": ["-O2", *WASM_MT_FLAGS], "debug": ["-O1", "-g", "-fsanitize=address,undefined"],
           "tsan": ["-O1", "-g", "-fsanitize=thread"]}.get(kind, ["-O2"])
    if not wasm:
        opt = [*opt, *NATIVE_FLAGS]
    cxx = str(LLVM) if wasm else "clang++"
    skip = NATIVE_ONLY if wasm else WASM_ONLY
    if node:
        skip |= {"main.cpp", "lsp.cpp"}
        node_headers = os.environ.get("NODE_API_INCLUDE")
        if not node_headers and (node_exe := shutil.which("node")):
            node_headers = Path(node_exe).resolve().parent.parent / "include" / "node"
        if not node_headers or not (Path(node_headers) / "node_api.h").is_file():
            sys.exit("Set NODE_API_INCLUDE to the directory containing node_api.h")
        opt += ["-fPIC", "-fvisibility=hidden", "-DNAPI_VERSION=8", f"-I{node_headers}", f"-I{ROOT / 'src'}"]
    stamp, flags = objdir / "flags", " ".join([cxx, *FLAGS, *opt])  # a change of flags rebuilds; an edit to this script does not
    shared = max(p.stat().st_mtime for p in (ROOT / "src").glob("*.h"))
    fresh = stamp.exists() and stamp.read_text() == flags
    objs = [(c, objdir / (c.stem + ".o")) for c in sorted((ROOT / "src").glob("*.cpp")) if c.name not in skip | {"client.cpp", "run.cpp"}]
    if not wasm:  # the sources' stamp, which a native patch carries (src/patch.cpp): wika and wika-run take each other's
        objs.append(native_stamp(objdir, kind))
    if node:
        objs.append((ROOT / "web" / "native-host.cpp", objdir / "native-host.o"))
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
        link = (WASM_MT_LINK if threads else WASM_LINK) if wasm else NATIVE_LINK
        if node:
            link = [*link, "-shared", *([] if LINUX else ["-undefined", "dynamic_lookup"])]
        subprocess.run([cxx, *(o for o in opt if o not in ("-mllvm", "-wasm-enable-sjlj")), *(str(o) for _, o in objs), *link, "-o", str(out)], check=True)
        if wasm:
            stamp_build(out, threads)
    if kind == "wasm":
        small(objs, cc, shared)
        client(objs, cc, objdir, opt)
    if not wasm and not node:
        native_run(objs, cc, objdir, opt, out)
    return out


def native_stamp(objdir, kind):
    """objdir/stamp.cpp: wikaStamp, a hash of every source file and the build's kind, and the machine its code is for. A
    native patch says which it was made by, and a binary runs only its own stamp's (wika and wika-run, linked from the
    same objects)."""
    h = hashlib.sha256(kind.encode())
    for f in sorted((ROOT / "src").iterdir()):
        if f.suffix in (".h", ".cpp"):
            h.update(f.name.encode() + b"\0" + f.read_bytes())
    src = objdir / "stamp.cpp"
    text = ('#if __x86_64__\n#define MACHINE "-x86_64"\n#else\n#define MACHINE "-arm64"\n#endif\n'
            f'extern const char wikaStamp[] = "{h.hexdigest()[:24]}" MACHINE;\n')
    if not src.exists() or src.read_text() != text:
        src.write_text(text)
    return src, objdir / "stamp.o"


def native_run(objs, cc, objdir, opt, out):
    """build/wika-run (wika-run-debug, ...): the native wika without its compiler or driver, which runs a patch (src/run.cpp,
    src/patch.cpp): an app's binary (wika bundle)."""
    src, obj, run = ROOT / "src" / "run.cpp", objdir / "run.o", out.with_name(out.name.replace("wika", "wika-run", 1))
    if not obj.exists() or obj.stat().st_mtime < max([src.stat().st_mtime] + [p.stat().st_mtime for p in (ROOT / "src").glob("*.h")]):
        if cc((src, obj)):
            sys.exit(1)
    keep = [o for c, o in objs if c.stem not in NOT_NATIVE_RUN] + [obj]
    if run.exists() and run.stat().st_mtime >= max(o.stat().st_mtime for o in keep):
        return
    subprocess.run(["clang++", *opt, *(str(o) for o in keep), *NATIVE_LINK, "-o", str(run)], check=True)


def client(objs, cc, objdir, opt):
    """wika-run.wasm: wika.wasm without its compiler or interpreter, for a client that only applies a server's patches and
    runs their modules (tools/wasm-reloc). The same objects, but those files, and src/client.cpp in their place."""
    src, obj, out = ROOT / "src" / "client.cpp", objdir / "client.o", ROOT / "build" / "wika-run.wasm"
    if not obj.exists() or obj.stat().st_mtime < max([src.stat().st_mtime] + [p.stat().st_mtime for p in (ROOT / "src").glob("*.h")]):
        if cc((src, obj)):
            sys.exit(1)
    keep = [o for c, o in objs if c.stem not in NOT_RUN] + [obj]
    # (and the sources its wika-abi stamp hashes: interp.cpp's, which it doesn't link, too)
    if out.exists() and out.stat().st_mtime >= max([o.stat().st_mtime for o in keep] + [f.stat().st_mtime for f in abi_sources()]):
        return
    subprocess.run([str(LLVM), *(o for o in opt if o not in ("-mllvm", "-wasm-enable-sjlj")), *(str(o) for o in keep), *WASM_LINK, "-o", str(out)], check=True)
    stamp_build(out)


# wika-small.wasm (web/site.mjs's): the compiler's files for size (-Oz), the runtime's as wika.wasm has them. A third
# smaller (1.4 MB -> 0.9 MB, 365 -> 280 KB compressed), as fast at run time; a compile takes about a third longer.
RUNTIME = {"rt", "gc", "jsval", "wasm", "buffer", "isolate", "txn", "fmath", "fuel", "interp", "effects"}
def small(objs, cc, shared):
    objdir, out = ROOT / "build" / "obj-wasm-small", ROOT / "build" / "wika-small.wasm"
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


def abi_sources():  # what a "wika-abi" stamp hashes (stamp_build)
    return [f for f in sorted((ROOT / "src").iterdir())
            if f.suffix == ".h" or (f.suffix == ".cpp" and f.stem not in COMPILER and f.name not in NATIVE_ONLY | {"client.cpp"})]


def stamp_build(path, threads=False):
    """Custom sections: "wika-build", a hash of the module as linked, and "wika-abi", a hash of what a patch depends on:
    the runtime's sources (headers, and every file but the compiler's) and whether memory is shared. wika.wasm and
    wika-run.wasm from the same sources share it, so one's patches apply in the other; a patch made under another is
    refused by name (web/wika.js), rather than failing somewhere in its state."""
    import hashlib
    b = path.read_bytes()
    leb = lambda n: bytes([(n >> 7 * i & 0x7f) | (0x80 if n >> 7 * (i + 1) else 0) for i in range(max(1, (n.bit_length() + 6) // 7))])
    abi = hashlib.sha256(b"threads" if threads else b"one thread")
    for f in abi_sources():
        abi.update(f.name.encode() + b"\0" + f.read_bytes())
    out = b
    for name, text in ((b"wika-build", hashlib.sha256(b).hexdigest()[:16].encode()), (b"wika-abi", abi.hexdigest()[:16].encode())):
        body = leb(len(name)) + name + text
        out += b"\0" + leb(len(body)) + body
    path.write_bytes(out)


def run_tests(*argv):
    """The test run itself is wika's (tools/run-tests.wika), run by the native build: the job list, the parallel runner,
    timeouts and retries. This file only builds what it tests."""
    return subprocess.run([str(build()), str(ROOT / "tools" / "run-tests.wika"), *map(str, argv)]).returncode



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
    """build/libwikagpu_dawn.dylib from std/gpu/wikagpu.cpp and Dawn, and build/libwikagpu.dylib, which std/gpu binds and
    which loads the first on its first call (std/gpu/wikagpu_lazy.c: `wika test` forks, and only a process that hasn't
    loaded Dawn may). Only what is stale. check: build and run the headless smoke test (std/gpu/wikagpu_check.c)."""
    d, src = dawn(), ROOT / "std" / "gpu" / "wikagpu.cpp"
    real, lazy = ROOT / "build" / "libwikagpu_dawn.dylib", ROOT / "std" / "gpu" / "wikagpu_lazy.c"
    lib = ROOT / "build" / "libwikagpu.dylib"
    if not real.exists() or real.stat().st_mtime < max(src.stat().st_mtime, (d / "lib" / "libwebgpu_dawn.a").stat().st_mtime):
        print("clang++ wikagpu.cpp", flush=True)
        subprocess.run(["clang++", *FLAGS, "-O2", "-fvisibility=hidden", "-dynamiclib", "-I", str(d / "include"), str(src),
                        str(d / "lib" / "libwebgpu_dawn.a"), *(a for f in GPU_FRAMEWORKS for a in ("-framework", f)), "-lobjc",
                        "-Wl,-exported_symbol,_fg_*", "-Wl,-dead_strip", "-install_name", "@rpath/libwikagpu_dawn.dylib", "-o", str(real)],
                       check=True)
    if not lib.exists() or lib.stat().st_mtime < lazy.stat().st_mtime:
        print("clang wikagpu_lazy.c", flush=True)
        subprocess.run(["clang", "-std=c11", "-Wall", "-O2", "-fvisibility=hidden", "-dynamiclib", str(lazy),
                        "-install_name", "@rpath/libwikagpu.dylib", "-o", str(lib)], check=True)
    if check:
        exe = ROOT / "build" / "wikagpu_check"
        subprocess.run(["clang", "-std=c11", "-Wall", "-Wextra", "-O1", str(ROOT / "std" / "gpu" / "wikagpu_check.c"), str(lib),
                        "-Wl,-rpath," + str(lib.parent), "-o", str(exe)], check=True)
        return subprocess.run([str(exe)]).returncode
    return 0


def install(where=None):
    """Build, then link <where>/wika (default ~/.local/bin) to build/wika. A link, not a copy: each rebuild is what
    runs, and wika finds std/ (and web/) beside the binary's real path."""
    exe = build()
    d = Path(where).expanduser() if where else Path.home() / ".local" / "bin"
    d.mkdir(parents=True, exist_ok=True)
    link = d / "wika"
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
        mt = "--wasm-mt" in sys.argv  # the threads build (wika-mt.wasm)
        exe = build("--debug" in sys.argv, "--wasm" in sys.argv or mt, threads=mt)
        sys.exit(1 if run_tests("test", exe, *[a for a in sys.argv[2:] if not a.startswith("--")]) else 0)
    elif cmd == "install":
        install(sys.argv[2] if len(sys.argv) > 2 else None)
    elif cmd == "wasm":
        build(wasm=True, threads="--threads" in sys.argv)
    elif cmd == "node":
        build(node=True)
    elif cmd == "ui":
        subprocess.run([sys.executable, ROOT / "std/uisurface/build.py"], check=True)
    elif cmd == "gpu":
        sys.exit(gpu("--check" in sys.argv))
    elif cmd == "tsan":
        n = int(sys.argv[2]) if len(sys.argv) > 2 and sys.argv[2].isdigit() else 4
        sys.exit(1 if run_tests("isolates", build(tsan=True), n, *[a for a in sys.argv[2:] if not a.isdigit()]) else 0)
    elif cmd == "fuzz":
        sys.exit(1 if run_tests("fuzz", build(True), *sys.argv[2:4]) else 0)  # [N [SEED]]
    else:
        build(cmd == "debug")
