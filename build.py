#!/usr/bin/env python3
"""Build and test fut.   python3 build.py [build | debug | wasm [--threads] | test [--debug | --wasm | --wasm-mt] [NAME...] | tsan [N] [NAME...] | fuzz [N] | gpu [--check] | clean]"""
import hashlib, json, os, random, re, shutil, subprocess, sys, time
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
# too slow interpreted for every run (over 2 s each, ui_test and lists_test over 14): FUT_INTERP=1 runs them
THREAD_SPECS = {"buffers.fut", "codes_isolates.fut", "frozen.fut", "isolates.fut", "shared.fut", "parallel.fut"}  # (they start isolates)
INTERP_SLOW = {"ui_test.fut", "lists_test.fut", "strings_test.fut", "js_test.fut", "clashes.fut", "gc.fut", "codes.fut", "gpu_fns.fut", "syntax2.fut", "measure.fut"}
NATIVE_SPECS = {"runs_test.fut", "gpu_test.fut", "gpu_particles.fut", "gpu_shader.fut", "ui_native.fut"}  # specs only the native build runs (std/tools/runs.fut: child processes; std/gpu: Dawn, as a C library; ui_native: std/ui's DOM stubs)
GPU_SPECS = {"gpu_test.fut", "gpu_particles.fut", "gpu_shader.fut", "gpu_profile_test.fut"}  # these need build/libfutgpu.dylib (python3 build.py gpu)
WASM_SPECS = {"hello_ui.fut", "ui_test.fut", "views.fut", "garden.fut", "dashboard.fut", "templates.fut", "components.fut", "keep.fut", "inspect.fut"}  # std/ui is the DOM's (a JavaScript module): the wasm build only
OPT_SPECS = {"escape.fut"}  # specs of what the optimizing tier does: not where there is none (split: patches; interpreted)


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
        link = (WASM_MT_LINK if threads else WASM_LINK) if wasm else ["-lobjc", "-lcurl", "-framework", "CoreServices"]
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
    subprocess.run(["clang++", *opt, *(str(o) for o in keep), "-lobjc", "-lcurl", "-framework", "CoreServices", "-o", str(run)], check=True)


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


class Interp(type(Path())):
    """fut.wasm, interpreting (FUT_INTERP, web/fut.js): it compiles, then runs the bodies in src/interp.cpp."""
    interp = True


class Split(type(Path())):
    """fut.wasm (or fut-mt.wasm), run split (FUT_SPLIT, web/fut.js): one instance compiles each change into a patch, and the program's
    instance only applies patches, as a client without sources does (tools/wasm-reloc)."""
    split = True


def runner(exe):
    """The command that runs a fut program: the native binary, or the WebAssembly build under Node."""
    if exe.suffix != ".wasm":
        return [str(exe)]
    return ["env", f"FUT_WASM={exe}", *(["FUT_SPLIT=1"] if getattr(exe, "split", False) else []),
            *(["FUT_INTERP=1"] if getattr(exe, "interp", False) else []), "node", str(ROOT / "web" / "run.mjs")]


def run_job(cmd, timeout=60, env=None):
    """subprocess.run for a test job, except that one running past timeout fails alone (status -9, its stderr says
    so) rather than stopping the whole run, and leaves where it was in build/hang/: Node's diagnostic report (its JS
    stack and what its event loop waits on) and, on macOS, a sample of its threads. For a rare hang."""
    hang = ROOT / "build" / "hang"
    node = "node" in cmd
    if node:
        env = dict(env or os.environ, NODE_OPTIONS=(os.environ.get("NODE_OPTIONS", "") + f" --report-on-signal --report-signal=SIGUSR2 --report-directory={hang}").strip())
    p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=env)
    try:
        out, err = p.communicate(timeout=timeout)
        return subprocess.CompletedProcess(cmd, p.returncode, out, err)
    except subprocess.TimeoutExpired:
        left = []
        hang.mkdir(parents=True, exist_ok=True)
        if node:
            before = set(hang.glob("report.*.json"))
            p.send_signal(__import__("signal").SIGUSR2)
            time.sleep(2)
            left += sorted(set(hang.glob("report.*.json")) - before)
        if shutil.which("sample"):
            f = hang / f"sample-{p.pid}.txt"
            subprocess.run(["sample", str(p.pid), "2", "-file", str(f)], capture_output=True, timeout=30)
            left += [f] if f.exists() else []
        p.kill()
        out, err = p.communicate()
        return subprocess.CompletedProcess(cmd, -9, out, err + f"\ntimed out after {timeout} s" + (f"; where it was: {', '.join(map(str, left))}" if left else "") + "\n")


def test(exe, only=()):
    """Each tests/*.fut lists `// expect: <line>` for stdout and optionally `// error: <text>` lines for stderr.
    A sibling .stderr file instead matches the complete diagnostic output and requires exit status 1.
    Each tests/specs/*.fut is run with `fut test` and must pass. Everything runs at once, one job per core;
    the hot reloads (tests/hot), if they fail under that load (they are timed), are rerun alone before they count.
    `only` keeps the jobs whose name contains any of its words."""

    def program(t, exe=exe):
        src = t.read_text()
        if exe.suffix == ".wasm" and "// native only" in src:  # e.g. the host builtins (exec, files), which wasm lacks yet
            return t.name + " (native only)", True, ""
        want = re.findall(r"// expect: ?(.*)", src)
        err = re.findall(r"// error: ?(.*)", src)
        r = run_job([*runner(exe), str(t)])
        exact = t.with_suffix(".stderr")
        if exact.exists():
            want_err = exact.read_text()
            got_err = r.stderr.replace(str(t), t.name)
            return t.name, r.stdout.splitlines() == want and r.returncode == 1 and got_err == want_err, (
                f"want stdout: {want}\n  got: {r.stdout.splitlines()} (exit {r.returncode})\n"
                f"  want stderr: {want_err}\n  got: {got_err}")
        ok = r.stdout.splitlines() == want and (all(e in r.stderr for e in err) and r.returncode != 0 if err else r.returncode == 0)
        return t.name, ok, f"want: {want}\n  got:  {r.stdout.splitlines()}\n  stderr: {r.stderr.strip()}"

    def patched(t):  # natively: the program compiled into a patch (fut --save-patch), which fut-run runs without its source
        want = re.findall(r"// expect: ?(.*)", t.read_text())
        out = ROOT / "build" / "patch" / (t.stem + ".patch")
        out.parent.mkdir(parents=True, exist_ok=True)
        r = run_job([str(exe), "--save-patch", str(out), str(t)])
        if r.returncode == 0:  # by fut-run (src/run.cpp), which has no compiler
            r = run_job([str(exe.with_name(exe.name.replace("fut", "fut-run", 1))), str(out)])
        return "patch: " + t.name, r.stdout.splitlines() == want and r.returncode == 0, f"want: {want}\n  got:  {r.stdout.splitlines()}\n  stderr: {r.stderr.strip()}"

    def spec(t, where="specs", exe=exe):  # specs written with test blocks (and the standard library's tests)
        if t.name in GPU_SPECS and not (ROOT / "build" / "libfutgpu.dylib").exists():
            return f"{where}/{t.name} (skipped: python3 build.py gpu builds std/gpu's library)", True, ""
        slow = where in ("cli", "commands")  # (tests/cli and tests/commands: each test runs fut again, several times)
        jobs = ["--jobs", "4"] if where == "cli" else []
        r = run_job([*runner(exe), "test", *(["--timeout", "300", *jobs] if slow else []), str(t)], timeout=600 if slow else 60)
        last = r.stdout.strip().splitlines()[-1] if r.stdout.strip() else "no output"
        return f"{where}/{t.name} ({last})", r.returncode == 0, (r.stdout + r.stderr).strip().replace("\n", "\n  ")

    def web(t):  # tests/web: native fut test drives Node's tools (web/site.mjs, web/worker.mjs, tools/wasm-reloc) on build/fut.wasm
        if not OUT.exists():
            return f"web/{t.name} (skipped: python3 build.py builds the fut that runs it)", True, ""
        r = run_job([str(OUT), "test", "--timeout", "300", str(t)], timeout=600)
        last = r.stdout.strip().splitlines()[-1] if r.stdout.strip() else "no output"
        return f"web/{t.name} ({last})", r.returncode == 0, (r.stdout + r.stderr).strip().replace("\n", "\n  ")

    def hot(name, exe=exe):  # tests/hot: native fut test runs each program with -w on exe (FUT_HOT), split when exe is
        harness = exe if exe.suffix != ".wasm" else OUT
        if not harness.exists():
            return f"{name} (skipped: python3 build.py builds the fut that runs it)", True, ""
        env = dict(os.environ, FUT_HOT=str(Path(exe).resolve()), FUT_HOT_SPLIT="1" if getattr(exe, "split", False) else "0")
        r = run_job([str(harness), "test", "--timeout", "300", "--jobs", "8", str(ROOT / "tests" / "hot" / "hot_test.fut")], timeout=600, env=env)
        last = r.stdout.strip().splitlines()[-1] if r.stdout.strip() else "no output"
        return f"{name} ({last})", r.returncode == 0, (r.stdout + r.stderr).strip().replace("\n", "\n  ")

    def check(name, fn, exe=exe):
        ok, detail = fn(exe)
        return name, ok, detail

    # programs, hot reloads and specs again, through patches; in fut-mt.wasm (whose reloads stop isolates on other
    # threads), the hot reloads and the specs that start isolates
    split = Split(exe) if exe.name in ("fut.wasm", "fut-mt.wasm") else None
    threaded = lambda t: exe.name != "fut-mt.wasm" or t.name in THREAD_SPECS
    # the specs and std's tests interpreted too (src/interp.cpp, the interpreting Worker's; not the slowest), unless all of it is already
    # (FUT_INTERP=1): nothing else runs the interpreter, which a new helper or instruction can break
    interp = Interp(exe) if exe.name == "fut.wasm" and not os.environ.get("FUT_INTERP") else None

    jobs = ([("hot/hot_test.fut", lambda: hot("hot/hot_test.fut"))]  # the slowest (they sleep) start first
            + [(t.name, lambda t=t: program(t)) for t in sorted((ROOT / "tests").glob("*.fut"))]
            + [("specs/" + t.name, lambda t=t: spec(t)) for t in sorted((ROOT / "tests" / "specs").glob("*.fut"))
               if not (exe.suffix == ".wasm" and t.name in NATIVE_SPECS) and not (exe.suffix != ".wasm" and t.name in WASM_SPECS)]
            + [("std/" + t.name, lambda t=t: spec(t, "std")) for t in sorted((ROOT / "std").glob("*/*_test.fut"))
               if not (exe.suffix != ".wasm" and t.name in WASM_SPECS) and not (exe.suffix == ".wasm" and t.name in NATIVE_SPECS)]
            + [("cli/" + t.name, lambda t=t: spec(t, "cli")) for t in sorted((ROOT / "tests" / "cli").glob("*_test.fut")) if exe.suffix != ".wasm"]  # fut's commands, in fut (natively: they run fut again)
            + [("examples/" + t.name, lambda t=t: spec(t, "examples")) for t in sorted((ROOT / "examples").glob("*.fut"))
               if 'test "' in t.read_text() and not (exe.suffix == ".wasm" and t.name in NATIVE_SPECS)]  # examples with test blocks
            + [("commands/" + t.name, lambda t=t: spec(t, "commands")) for t in sorted((ROOT / "tests" / "commands").glob("*_test.fut"))]  # fut's commands through run(): native and wasm
            + [("web/" + t.name, lambda t=t: web(t)) for t in sorted((ROOT / "tests" / "web").glob("*_test.fut")) if exe.name == "fut.wasm"]  # the Node tools around fut.wasm
            + [(n, lambda n=n, f=f: check(n, f)) for n, f in RUNNER_TESTS if exe.suffix != ".wasm" or f is not runner_lsp]
            + (isolateJobs(exe, 4) if exe == OUT else [])
            + [("patch: " + t.name, lambda t=t: patched(t)) for t in sorted((ROOT / "tests").glob("*.fut"))
               if exe.suffix != ".wasm" and not t.with_suffix(".stderr").exists() and "// error:" not in t.read_text()]
            + ([("split: hot/hot_test.fut", lambda: hot("split: hot/hot_test.fut", split))]
               + [("split: " + t.name, lambda t=t: ("split: " + t.name, *program(t, split)[1:])) for t in sorted((ROOT / "tests").glob("*.fut")) if threaded(t)]
               + [("split: specs/" + t.name, lambda t=t: ("split: " + (r := spec(t, "specs", split))[0], *r[1:]))
                  for t in sorted((ROOT / "tests" / "specs").glob("*.fut")) if t.name not in NATIVE_SPECS | OPT_SPECS and threaded(t)]
               + [("split: std/" + t.name, lambda t=t: ("split: " + (r := spec(t, "std", split))[0], *r[1:]))
                  for t in sorted((ROOT / "std").glob("*/*_test.fut")) if t.name not in NATIVE_SPECS and threaded(t)]
               if split else [])
            + ([("interpreted: specs/" + t.name, lambda t=t: ("interpreted: " + (r := spec(t, "specs", interp))[0], *r[1:]))
                for t in sorted((ROOT / "tests" / "specs").glob("*.fut")) if t.name not in NATIVE_SPECS | INTERP_SLOW | OPT_SPECS]
               + [("interpreted: std/" + t.name, lambda t=t: ("interpreted: " + (r := spec(t, "std", interp))[0], *r[1:]))
                  for t in sorted((ROOT / "std").glob("*/*_test.fut")) if t.name not in NATIVE_SPECS | INTERP_SLOW]
               if interp else []))  # the plain native build: wasm runs one isolate (docs/isolates.md,
    # phase 5), and the sanitizer builds are slow enough that more load makes timed tests (expect grows) flaky
    def safe(name, job):  # a job that raises (a runner's own timeout, say) fails alone, with what it raised
        try:
            return job()
        except Exception as e:
            return name, False, f"{type(e).__name__}: {e}"
    jobs = [lambda name=name, job=job: safe(name, job) for name, job in jobs if not only or any(w in name for w in only)]
    start = time.time()
    with ThreadPoolExecutor(os.cpu_count() or 8) as ex:
        results = list(ex.map(lambda job: job(), jobs))
    again = {"hot/hot_test.fut": exe} | ({"split: hot/hot_test.fut": split} if split else {})
    retried = [name for name, ok, _ in results if not ok and name.split(" (")[0] in again]
    results = [hot(name.split(" (")[0], again[name.split(" (")[0]]) if name in retried else (name, ok, detail) for name, ok, detail in results]
    failed = 0
    for name, ok, detail in results:
        print(f"{'ok  ' if ok else 'FAIL'} {name}")
        if not ok:
            failed += 1
            print("  " + detail)
    print(("all tests passed" if not failed else f"{failed} failed") + f" in {time.time() - start:.1f}s"
          + (f" (rerun alone: {', '.join(retried)})" if retried else ""))
    return failed


def runner_ts(exe):
    """tools/ts, the TypeScript translator (fut code): its tests, then each tools/ts/tests/run/*.ts translated and run
    prints what Node prints for it (a .out file stands in for Node where the TypeScript isn't erasable). Native only:
    both run programs (run(), exec())."""
    if exe.suffix == ".wasm":
        return True, ""
    t = subprocess.run([*runner(exe), "test", str(ROOT / "tools" / "ts" / "ts_test.fut")], capture_output=True, text=True, timeout=120)
    d = subprocess.run([*runner(exe), str(ROOT / "tools" / "ts" / "diff.fut"), str(ROOT / "tools" / "ts" / "tests" / "run")],
                       capture_output=True, text=True, timeout=300, env={**os.environ, "FUT_TS": str(ROOT / "tools" / "ts")})
    bad = [r.stdout + r.stderr for r in (t, d) if r.returncode]
    return not bad, "\n  ".join(bad)


def runner_codes(exe):
    """Error codes: every "@code" in the source is registered in errors.cpp, every registered one is used, and each is
    raised by tests/specs/codes.fut unless exempt below. fut explain prints a code's rule and fix."""
    src = "".join(p.read_text() for p in sorted((ROOT / "src").glob("*.[ch]*")) if p.name != "errors.cpp")
    used = set(re.findall(r'"@([a-z-]+) ', src)) | {"manifest"}  # pkg.cpp appends [manifest] itself
    used |= set(re.findall(r'"(gpu-[a-z]+)"', (ROOT / "src" / "gpu_flow.cpp").read_text()))  # warnings and notes
    used |= set(re.findall(r'"(hot-[a-z]+)"', (ROOT / "std" / "tools" / "perf.fut").read_text()))  # fut perf's findings
    table = (ROOT / "src" / "errors.cpp").read_text()
    registered = re.findall(r'\{"([a-z-]+)", "', table)
    tested = set(re.findall(r"\[([a-z-]+)\]", "".join((ROOT / "tests" / "specs" / f).read_text() for f in ["codes.fut", "codes_isolates.fut"])))
    exempt = {"not-in-interface": "needs packages: tests/commands/api_test.fut checks it", "manifest": "needs a fut.pkg",
              "stale-call": "needs a hot reload", "memory": "needs memory to run out", "js": "needs JavaScript modules",
              "isolate": "needs one isolate to fail while another runs", "replay": "needs fut --replay: tests/cli/commands_test.fut checks it",
              **{c: "fut perf's finding: tests/cli/profile_test.fut checks it" for c in ("hot-alloc", "hot-generic", "hot-deopt", "hot-unoptimized")}}
    # every error the source raises states its code: a format string passed to ERR, rtError, fail or failAt starts "@code "
    uncoded = []
    for f in sorted((ROOT / "src").glob("*.[ch]*")):
        t = f.read_text()
        for m in re.finditer(r'\b(ERR\(|rtError\(ra,|fail\(|failAt\([^"()]*,)\s*"((?:[^"\\]|\\.)*)"', t):
            if not m.group(2).startswith("@") and m.group(2) not in ("%s", "c") and not m.group(2).startswith(("internal", "param order")):
                uncoded.append(f"{f.name}:{t.count(chr(10), 0, m.start()) + 1}: {m.group(2)[:60]}")
    e = subprocess.run([*runner(exe), "explain", "index"], capture_output=True, text=True, timeout=60)
    u = subprocess.run([*runner(exe), "explain", "nope"], capture_output=True, text=True, timeout=60)
    missing = {"unregistered": sorted(used - set(registered)), "unused": sorted(set(registered) - used),
               "untested": sorted(set(registered) - tested - set(exempt)), "dup": len(registered) != len(set(registered)), "uncoded": uncoded}
    ok = (not any(missing.values()) and e.returncode == 0 and e.stdout.startswith("index: ") and "\nfix: " in e.stdout
          and u.returncode == 1)
    return ok, f"{missing}\n  explain: {e.stdout!r} {e.stderr!r} / {u.returncode}"


def runner_fmath(exe):
    """std/math's functions (src/fmath.cpp) against the platform's libm: within 1 ulp over random arguments in every
    range, exact where exact is representable (tools/fmathcheck.cpp)."""
    if exe.suffix == ".wasm":
        return True, ""  # (it compares with the native libm; determinism.fut checks wasm's bits)
    out = ROOT / "build" / "fmathcheck"
    c = subprocess.run(["clang++", "-O2", "-ffp-contract=off", "-DFMATH_ONLY", "-std=c++23", "-o", str(out),
                        str(ROOT / "tools" / "fmathcheck.cpp"), str(ROOT / "src" / "fmath.cpp")], capture_output=True, text=True)
    if c.returncode:
        return False, c.stderr
    r = subprocess.run([str(out), "200000"], capture_output=True, text=True, timeout=120)
    return r.returncode == 0, r.stdout


def runner_lsp(exe):
    r = subprocess.run([sys.executable, str(ROOT / "tests" / "lsp_test.py"), str(exe)],
                       capture_output=True, text=True, timeout=60)
    return r.returncode == 0, (r.stdout + r.stderr).strip()


RUNNER_TESTS = [("std/math: within 1 ulp of libm, exact cases exact", runner_fmath),
                ("fut lsp: diagnostics, navigation, rename and editor features over stdio", runner_lsp),
                ("tools/ts: the TypeScript translator's tests, and its output against Node's", runner_ts),
                ("error codes: registered, used, raised, explained", runner_codes)]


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


def isolated(exe, t, n):
    """A spec run in n isolates at once in one process: it must pass in every one, and under `tsan` the sanitizer must
    report nothing; time isn't measured there (FUT_UNTIMED), since TSan and N isolates per core bend it."""
    r = subprocess.run([str(exe), "test", "--isolates", str(n), str(t)], capture_output=True, text=True, timeout=600,
                       env={**os.environ, "TSAN_OPTIONS": "halt_on_error=1 second_deadlock_stack=1",
                            **({"FUT_UNTIMED": "1"} if "tsan" in exe.name else {})})
    ok = r.returncode == 0 and "WARNING: ThreadSanitizer" not in r.stderr
    return f"isolates: specs/{t.name}", ok, (r.stdout[-2000:] + r.stderr[-6000:]).strip().replace("\n", "\n  ")


def isolateJobs(exe, n):
    return [(f"isolates: specs/{t.name}", lambda t=t: isolated(exe, t, n)) for t in sorted((ROOT / "tests" / "specs").glob("*.fut"))
            if t.name not in WASM_SPECS]


def isolates(exe, n, only=()):
    """`tsan`: every spec in n isolates at once, under ThreadSanitizer, one job per core."""
    jobs = [job for name, job in isolateJobs(exe, n) if not only or any(w in name for w in only)]
    with ThreadPoolExecutor(os.cpu_count() or 8) as ex:
        results = list(ex.map(lambda job: job(), jobs))
    failed = 0
    for name, ok, detail in results:
        print(f"{'ok  ' if ok else 'FAIL'} {name}")
        if not ok:
            failed += 1
            print("  " + detail)
    print(f"isolates: {failed} failed (each spec in {n} isolates)")
    return failed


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
        sys.exit(1 if test(build("--debug" in sys.argv, "--wasm" in sys.argv or mt, threads=mt), [a for a in sys.argv[2:] if not a.startswith("--")]) else 0)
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
        sys.exit(1 if isolates(build(tsan=True), n, [a for a in sys.argv[2:] if not a.isdigit()]) else 0)
    elif cmd == "fuzz":
        sys.exit(1 if fuzz(build(True), int(sys.argv[2]) if len(sys.argv) > 2 else 300) else 0)
    else:
        build(cmd == "debug")
