#!/usr/bin/env python3
"""Build and test fut.   python3 build.py [build | debug | wasm [--threads] | test [--debug | --wasm | --wasm-mt] [NAME...] | tsan [N] [NAME...] | fuzz [N] | gpu [--check] | clean]"""
import hashlib, json, os, random, re, shutil, subprocess, sys, tempfile, time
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
NATIVE_ONLY, WASM_ONLY = {"main.cpp", "jit.cpp", "lsp.cpp", "sys.cpp", "patch.cpp", "run.cpp"}, {"wasm.cpp", "interp.cpp"}
COMPILER = {"compile", "opt", "api", "pkg", "testcache"}  # the compiler's files: not in "fut-abi" (stamp_build)
NOT_NATIVE_RUN = COMPILER | {"main", "lsp"}  # what build/fut-run leaves out (src/run.cpp stands in for it): it neither compiles nor drives
NOT_RUN = COMPILER | {"interp"}  # what fut-run.wasm leaves out (client.cpp stands in for it): it neither compiles nor interprets
# too slow interpreted for every run (over 2 s each, ui_test and lists_test over 14): FUT_INTERP=1 runs them
THREAD_SPECS = {"buffers.fut", "codes_isolates.fut", "frozen.fut", "isolates.fut", "shared.fut", "parallel.fut"}  # (they start isolates)
INTERP_SLOW = {"ui_test.fut", "lists_test.fut", "strings_test.fut", "js_test.fut", "clashes.fut", "gc.fut", "codes.fut", "gpu_fns.fut", "syntax2.fut", "measure.fut"}
NATIVE_SPECS = {"runs_test.fut", "gpu_test.fut", "gpu_particles.fut", "gpu_shader.fut", "ui_native.fut"}  # specs only the native build runs (std/tools/runs.fut: child processes; std/gpu: Dawn, as a C library; ui_native: std/ui's DOM stubs)
GPU_SPECS = {"gpu_test.fut", "gpu_particles.fut", "gpu_shader.fut"}  # these need build/libfutgpu.dylib (python3 build.py gpu)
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
        link = (WASM_MT_LINK if threads else WASM_LINK) if wasm else ["-lobjc", "-lcurl"]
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
    subprocess.run(["clang++", *opt, *(str(o) for o in keep), "-lobjc", "-lcurl", "-o", str(run)], check=True)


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


def run_job(cmd, timeout=60):
    """subprocess.run for a test job, except that one running past timeout fails alone (status -9, its stderr says
    so) rather than stopping the whole run, and leaves where it was in build/hang/: Node's diagnostic report (its JS
    stack and what its event loop waits on) and, on macOS, a sample of its threads. For a rare hang."""
    hang = ROOT / "build" / "hang"
    node = "node" in cmd
    env = dict(os.environ, NODE_OPTIONS=(os.environ.get("NODE_OPTIONS", "") + f" --report-on-signal --report-signal=SIGUSR2 --report-directory={hang}").strip()) if node else None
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
    a hot-reload test that fails under that load (they are timed) is rerun alone before it counts.
    `only` keeps the jobs whose name contains any of its words."""
    shutil.rmtree(ROOT / "build" / "hot", ignore_errors=True)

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
        r = run_job([*runner(exe), "test", str(t)])
        last = r.stdout.strip().splitlines()[-1] if r.stdout.strip() else "no output"
        return f"{where}/{t.name} ({last})", r.returncode == 0, (r.stdout + r.stderr).strip().replace("\n", "\n  ")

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

    jobs = ([("hot reload: " + n, lambda n=n, f=f: check("hot reload: " + n, f)) for n, f in HOT_TESTS]  # the slowest (they sleep) start first
            + [(t.name, lambda t=t: program(t)) for t in sorted((ROOT / "tests").glob("*.fut"))]
            + [("specs/" + t.name, lambda t=t: spec(t)) for t in sorted((ROOT / "tests" / "specs").glob("*.fut"))
               if not (exe.suffix == ".wasm" and t.name in NATIVE_SPECS) and not (exe.suffix != ".wasm" and t.name in WASM_SPECS)]
            + [("std/" + t.name, lambda t=t: spec(t, "std")) for t in sorted((ROOT / "std").glob("*/*_test.fut"))
               if not (exe.suffix != ".wasm" and t.name in WASM_SPECS) and not (exe.suffix == ".wasm" and t.name in NATIVE_SPECS)]
            + [("examples/" + t.name, lambda t=t: spec(t, "examples")) for t in sorted((ROOT / "examples").glob("*.fut"))
               if 'test "' in t.read_text() and not (exe.suffix == ".wasm" and t.name in NATIVE_SPECS)]  # examples with test blocks
            + [(n, lambda n=n, f=f: check(n, f)) for n, f in RUNNER_TESTS if exe.suffix != ".wasm" or f not in (runner_lsp, runner_refs, runner_files, runner_procs)]
            + (isolateJobs(exe, 4) if exe == OUT else [])
            + [("patch: " + t.name, lambda t=t: patched(t)) for t in sorted((ROOT / "tests").glob("*.fut"))
               if exe.suffix != ".wasm" and not t.with_suffix(".stderr").exists() and "// error:" not in t.read_text()]
            + ([("split: hot reload: " + n, lambda n=n, f=f: check("split: hot reload: " + n, f, split)) for n, f in HOT_TESTS]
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
    hot = {"hot reload: " + n: (f, exe) for n, f in HOT_TESTS} | ({"split: hot reload: " + n: (f, split) for n, f in HOT_TESTS} if split else {})
    retried = [name for name, ok, _ in results if not ok and name in hot]
    results = [check(name, *hot[name]) if name in retried else (name, ok, detail) for name, ok, detail in results]
    failed = 0
    for name, ok, detail in results:
        print(f"{'ok  ' if ok else 'FAIL'} {name}")
        if not ok:
            failed += 1
            print("  " + detail)
    print(("all tests passed" if not failed else f"{failed} failed") + f" in {time.time() - start:.1f}s"
          + (f" (rerun alone: {', '.join(retried)})" if retried else ""))
    return failed


def live(exe, files, edits, settle=0.4, timeout=6, flags=()):
    """Run files[0] with -w, apply edits [(file, text)] one at a time while it runs (file "<stdin>" types the
    text into its live REPL); return (stdout, stderr)."""
    (ROOT / "build" / "hot").mkdir(parents=True, exist_ok=True)
    d = Path(tempfile.mkdtemp(dir=ROOT / "build" / "hot"))  # each test its own directory: they run at once
    for name, text in files.items():
        (d / name).parent.mkdir(parents=True, exist_ok=True)
        (d / name).write_text(text)
    p = subprocess.Popen([*runner(exe), *flags, "-w", str(d / next(iter(files)))], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    for name, text in edits:
        time.sleep(settle)
        if name == "<stdin>":
            p.stdin.write(text), p.stdin.flush()
        else:
            (d / name).write_text(text)
    try:
        out, err = p.communicate(timeout=timeout if p.poll() is None else 1)
    except subprocess.TimeoutExpired:
        p.kill()
        out, err = p.communicate()
    return out, err


def hot_methods_and_main(exe):
    """Patch a method; a syntax error keeps the old code running; editing main() restarts it."""
    prog = ("class Gen {{ fn value() {{ return {v} }} }}\n"
            "fn main() {{ var g = Gen() var last = 0\n"
            "  while true {{ var v = g.value()\n"
            "    if v != last {{ print(\"{{v}}{tag}\") last = v }}\n"
            "    if v == 3 {{ return }}\n"
            "    sleep(0.01) }} }}\n")
    out, err = live(exe, {"a.fut": prog.format(v=1, tag="a")},
                    [("a.fut", prog.format(v=2, tag="a")), ("a.fut", prog.format(v="(", tag="a")),
                     ("a.fut", prog.format(v=2, tag="b")), ("a.fut", prog.format(v=3, tag="b"))])
    ok = out.split() == ["1a", "2a", "2b", "3b"] and "restarting" in err and "error: unexpected" in err
    return ok, f"stdout: {out!r}\n  stderr: {err!r}"


def hot_imports_stale_hook(exe):
    """Edits to an imported file patch in; a no-op save changes nothing; reload() runs after each patch;
    changing a function's parameters while an old frame still calls it is a clean runtime error."""
    main = ("import \"lib.fut\"\n"
            "fn reload() { print(\"hook\") }\n"
            "fn spin() { var last = 0\n"
            "  while true { var r = f(1)\n"
            "    if r != last { print(r) last = r }\n"
            "    sleep(0.01) } }\n"
            "fn main() { spin() }\n")
    out, err = live(exe, {"m.fut": main, "lib.fut": "pub fn f(a) { return a }\n"},
                    [("lib.fut", "pub fn f(a) { return a + 1 }\n"), ("m.fut", main),
                     ("lib.fut", "pub fn f(a, b) { return b }\n"), ("m.fut", main.replace("f(1)", "f(1, 7)")),
                     ("m.fut", main.replace("f(1)", "f(1, 7)") + "\n")], timeout=1)
    # lib change -> patch + hook; no-op save; arity change alone fails to compile (m.fut still calls f(1));
    # fixing the caller patches it, but spin()'s running frame is old code -> stale-call error; the next
    # save reruns main() and the new spin() prints 7.
    ok = (out.split()[:3] == ["1", "hook", "2"] and out.split()[-1] == "7" and "no code changes" in err
          and "expects 2 arguments" in err and "stale call to 'f'" in err)
    return ok, f"stdout: {out!r}\n  stderr: {err!r}"


def hot_repl_and_reset(exe):
    """Lines typed into a running program run in it; editing a var's declaration resets it (other state survives);
    functions defined at the REPL outlive file reloads; after a runtime error the REPL can still inspect state."""
    prog = ("class P {{ fn init(hp) {{ self.hp = hp }} }}\nvar p = P(10)\nvar speed = {s}\nvar hits = 0\n"
            "fn main() {{ var n = 0\n  while n < 100 {{ n += 1 hits += 1 sleep(0.02) }}\n  print(\"end {{p.hp}} {{speed}}\")\n  nil.x }}\n")
    out, err = live(exe, {"g.fut": prog.format(s=5)},
                    [("<stdin>", "p.hp\np.hp = 99\nfn twice(x) {\n  return x * 2 }\n"), ("<stdin>", "twice(speed)\n"),
                     ("g.fut", prog.format(s=7)), ("<stdin>", "twice(speed)\nhits > 0\n")] + [("<stdin>", "")] * 6 +
                    [("<stdin>", "speed + 1\n")], settle=0.3, timeout=1)
    ok = out.split() == ["10", "10", "14", "true", "end", "99", "7", "8"] and "reset speed" in err and "nil has no field" in err
    return ok, f"stdout: {out!r}\n  stderr: {err!r}"


def hot_reclaim(exe):
    """Many reloads of a running program must not grow live machine code without bound."""
    prog = "fn body() {{ var x = {n} {pad} return x }}\nfn main() {{ while true {{ body() sleep(0.005) }} }}\n"
    pad = " ".join(f"x = x + {i}" for i in range(400))
    out, err = live(exe, {"r.fut": prog.format(n=0, pad=pad)},
                    [("r.fut", prog.format(n=i, pad=pad)) for i in range(1, 25)], settle=0.25, timeout=1)
    sizes = [int(m) for m in re.findall(r"(\d+) KB code", err)]
    ok = len(sizes) >= 20 and max(sizes) <= 2 * sizes[0] + 64
    return ok, f"code sizes KB: {sizes}\n  stderr tail: {err[-300:]!r}"


def hot_reload_rollback(exe):
    """A reload whose new top level fails is undone: the data it changed and its code. The next good reload
    initializes the var the failed one added."""
    head = "var hp = 10\nvar hist = []\n"
    main = "fn main() { var last = 0\n  while true { var v = tick()\n    if v != last { print(\"v{v} hp{hp}\") last = v }\n    if v == 3 { return }\n    sleep(0.01) } }\n"
    bad = head + "fn fail() { hp = 0 hist.push(1) throw \"migration failed\" }\nvar boom = fail()\nfn tick() { return 2 }\n" + main
    good = head + "var boom = 5\nfn tick() { return boom - 2 + len(hist) }\n" + main
    out, err = live(exe, {"t.fut": head + "fn tick() { return 1 }\n" + main}, [("t.fut", bad), ("t.fut", good)])
    ok = out.split() == ["v1", "hp10", "v3", "hp10"] and "migration failed" in err and "reload rolled back" in err
    return ok, f"stdout: {out!r}\n  stderr: {err!r}"


def hot_result_type(exe):
    """Callers compiled while a function declared `: num` rely on that; changing its result type recompiles them."""
    prog = ("fn half(n){sig} {{ return {body} }}\n"
            "fn show() {{ return half(4) + 1 }}\n"
            "fn main() {{ var last = 0\n"
            "  while true {{ var v = show()\n"
            "    if v != last {{ print(v) last = v }}\n"
            "    if v == \"h1\" {{ return }}\n"
            "    sleep(0.01) }} }}\n")
    out, err = live(exe, {"r.fut": prog.format(sig=": num", body="n / 2")}, [("r.fut", prog.format(sig=": str", body="\"h\""))])
    ok = out.split() == ["3", "h1"]
    return ok, f"stdout: {out!r}\n  stderr: {err!r}"


def hot_optional(exe):
    """A function gains an optional parameter: its callers recompile and keep passing one argument (the other is
    nil), including the copy inlined into running optimized code. (Old code still running that calls it directly
    traps as a stale call, as for any change to a function's parameters.)"""
    prog = ("fn tag(x{p}) {{ return {body} }}\n"
            "fn show(i) {{ return tag(1) }}\n"
            "fn main() {{ var last = \"\"\n"
            "  while true {{ var v = \"\"\n"
            "    for i in 0..2000 {{ v = show(i) }}\n"
            "    if v != last {{ print(v) last = v }}\n"
            "    if v == \"b1nil\" {{ return }}\n"
            "    sleep(0.01) }} }}\n")
    out, err = live(exe, {"o.fut": prog.format(p="", body="\"a{x}\"")}, [("o.fut", prog.format(p=", y?", body="\"b{x}{y}\""))])
    ok = out.split() == ["a1", "b1nil"]
    return ok, f"stdout: {out!r}\n  stderr: {err!r}"


def hot_inlined(exe):
    """A function the optimizing tier inlined into hot callers (and into a loop running in optimized code) changes:
    the next calls, and the running loop's next iteration, see the new body."""
    prog = ("fn val(x) {{ return x * 0 + {k} }}\n"
            "fn show(x) {{ return val(x) + val(x + 1) }}\n"
            "fn main() {{ var last = 0\n"
            "  while true {{ var v = 0\n"
            "    for i in 0..2000 {{ v = show(i) + val(i) }}\n"
            "    if v != last {{ print(v) last = v }}\n"
            "    if v == 21 {{ return }}\n"
            "    sleep(0.01) }} }}\n")
    out, err = live(exe, {"inl.fut": prog.format(k=1)}, [("inl.fut", prog.format(k=7))])
    ok = out.split() == ["3", "21"]
    # and one reloaded while the loop is in a call (spin's, or sleep's): no iteration after it may run the old val()
    # inlined. ver() is called (it loops), so new from the next call on (an old one may be running when the reload
    # comes): a new ver() then an old val() is what's wrong.
    prog2 = ("fn val() {{ return {k} }}\n"
             "fn ver() {{ for i in 0..1 {{ }} return {k} }}\n"
             "fn spin() {{ var t = 0  for i in 0..3000 {{ t += i }} return t }}\n"
             "fn main() {{ var a = 0  var last = 0\n"
             "  while true {{ var v = val()\n"
             "    if a == 7 && v != 7 {{ print(\"stale\") }}\n"
             "    if v != last {{ print(v) last = v }}\n"
             "    if v == 7 {{ return }}\n"
             "    spin()  sleep(0.001)  a = ver() }} }}\n")
    out2, err2 = live(exe, {"inl2.fut": prog2.format(k=1)}, [("inl2.fut", prog2.format(k=7))])
    ok = ok and out2.split() == ["1", "7"]
    return ok, f"stdout: {out!r} {out2!r}\n  stderr: {err!r} {err2!r}"


def hot_warm(exe):
    """A function in tier 2 changes: its new body starts nearly hot (seedHot), back in tier 2 after its 60 calls since
    the reload rather than 1000. (Called through a list, so main's tier 2 doesn't inline it.)"""
    if getattr(exe, "split", False):
        return True, ""  # (a split program's instance only applies patches: it has no tier 2)
    prog = ("fn step(x) {{ return x * 0 + {k} }}\n"
            "fn tick(n) {{ var v = 0  var f = [step]  for i in 0..n {{ v = f[0](i) }} return v }}\n"
            "fn main() {{ var ticks = 0  var n = 300\n"
            "  while true {{ var v = tick(n)\n"
            "    if v == 7 {{ ticks += 1  n = 10 }}\n"
            "    if ticks == 6 {{ print(\"done\") return }}\n"
            "    sleep(0.01) }} }}\n")
    out, err = live(exe, {"w.fut": prog.format(k=1)}, [("w.fut", prog.format(k=7))], settle=1.0, flags=("-v",))
    after = err.split("patched step", 1)
    ok = out.split() == ["done"] and len(after) == 2 and "tier 2: step" in after[0] and "tier 2: step" in after[1]
    return ok, f"stdout: {out!r}\n  stderr: {err[-600:]!r}"


def hot_inlined_method(exe):
    """A method the optimizing tier inlined (its receiver's class checked) changes: the running loop sees the new body."""
    prog = ("class P {{\n  fn init(k) {{ self.k = k }}\n  fn val(x) {{ return x * 0 + self.k + {k} }}\n}}\n"
            "fn main() {{ var last = 0  var p = P(0)\n"
            "  while true {{ var v = 0\n"
            "    for i in 0..2000 {{ v = p.val(i) + p.val(i + 1) }}\n"
            "    if v != last {{ print(v) last = v }}\n"
            "    if v == 14 {{ return }}\n"
            "    sleep(0.01) }} }}\n")
    out, err = live(exe, {"m.fut": prog.format(k=1)}, [("m.fut", prog.format(k=7))])
    ok = out.split() == ["2", "14"]
    return ok, f"stdout: {out!r}\n  stderr: {err!r}"


def hot_invariant(exe):
    """A class gains an invariant while its methods run optimized: the next outside call that breaks it raises."""
    prog = ("class Acct {{\n  var n = 0\n{inv}  fn take() {{ self.n -= 1  return self.n }}\n}}\n"
            "fn main() {{ var a = Acct()\n"
            "  while true {{ var v = \"ok\"\n"
            "    for i in 0..2000 {{ a.n = 0  try {{ a.take() }} catch e {{ v = \"caught\" }} }}\n"
            "    print(v)\n"
            "    if v == \"caught\" {{ return }}\n"
            "    sleep(0.01) }} }}\n")
    out, err = live(exe, {"acct.fut": prog.format(inv="")}, [("acct.fut", prog.format(inv="  invariant self.n >= 0\n"))])
    lines = out.split()
    ok = lines and lines[-1] == "caught" and set(lines) <= {"ok", "caught"}
    return ok, f"stdout: {out!r}\n  stderr: {err!r}"


def hot_collection_notice(exe):
    initial = "class State { var ready = false }\nvar existing = State()\nfn main() { while !existing.ready { sleep(0.01) } }\n"
    updated = initial.replace("var ready", "var items = [] var ready") + (
        "fn reload() { print(existing.items, State().items) existing.ready = true }\n")
    out, err = live(exe, {"state.fut": initial}, [("state.fut", updated)])
    return (out.strip() == "nil []" and "State.items starts as [] on construction" in err), f"stdout: {out!r}\nstderr: {err!r}"


def hot_var_type(exe):
    """A top-level var's type is checked at stores from the REPL too; changing it recompiles the functions that store."""
    prog = ("var level{sig}\nfn set(v) {{ level = v }}\n"
            "fn main() {{ while true {{ try {{ set(\"s\") print(\"ok {{level}}\") return }} catch e {{ }} sleep(0.01) }} }}\n")
    out, err = live(exe, {"v.fut": prog.format(sig=": num = 0")},
                    [("<stdin>", "level = \"x\"\nlevel\n"), ("v.fut", prog.format(sig=": str = \"a\""))])
    ok = out.split() == ["0", "ok", "s"] and "var 'level' must be num, got a string [type]" in err  # a literal: a compile error
    return ok, f"stdout: {out!r}\n  stderr: {err!r}"


def hot_effects(exe):
    """Changing a function's declared effects takes effect at the next call, like a changed result type: a call that
    its old declaration forbade succeeds once the new one allows it."""
    prog = ("fn now() {{ return clock() }}\n"  # undeclared: checked when it runs (a direct clock() is a compile error under ! io)
            "fn stamp(){sig} {{ return \"t\" + str(now() > 0) }}\n"
            "fn main() {{ var last = \"\"\n"
            "  while true {{ var v = \"\"\n"
            "    try {{ v = stamp() }} catch e {{ v = \"denied\" }}\n"
            "    if v != last {{ print(v) last = v }}\n"
            "    if v == \"ttrue\" {{ return }}\n"
            "    sleep(0.01) }} }}\n")
    out, err = live(exe, {"e.fut": prog.format(sig=" ! io")}, [("e.fut", prog.format(sig=" ! io, clock"))])
    ok = out.split() == ["denied", "ttrue"]
    return ok, f"stdout: {out!r}\n  stderr: {err!r}"


def hot_packages(exe):
    """Across packages: a private addition in a dependency recompiles only that package, an edit to its body
    takes effect, and (wasm) an edited JS module replaces the functions bound to it; a broken edit keeps the old."""
    wasm = exe.suffix == ".wasm"
    prog = ('import "geom"\n' + ('extern tag fn tag(str): str\n' if wasm else 'fn tag(s) { return s }\n') +
            'fn main() { var last = ""\n  for i in 0..80 { var v = tag("" + geom.area(1)) if v != last { print(v) last = v } sleep(0.03) } }\n')
    files = {"hp/app/main.fut": prog, "hp/app/fut.pkg": "name app\ndep geom ../geom\n" + ("js tag ./tag.js\n" if wasm else ""),
             "hp/app/tag.js": "export const tag = (s) => s;\n",
             "hp/geom/fut.pkg": "name geom\n", "hp/geom/geom.fut": "pub fn area(r) { return r * 3 }\n"}
    edits = [("hp/geom/geom.fut", "pub fn area(r) { return r * 3 }\nfn extra() { return 1 }\n"),
             ("hp/geom/geom.fut", "pub fn area(r) { return r * 4 }\nfn extra() { return 1 }\n")]
    if wasm:
        edits += [("hp/app/tag.js", "export const tag = (s) => {\n"), ("hp/app/tag.js", "export const tag = (s) => s + '!';\n")]
    out, err = live(exe, files, edits, settle=0.5, timeout=8)
    logs = [l for l in err.splitlines() if l.startswith("[fut] added") or l.startswith("[fut] patched")]
    want = ["3", "4"] + (["4!"] if wasm else [])
    ok = (out.splitlines() == want and logs and "added geom/geom.extra" in logs[0] and "main" not in logs[0]
          and (not wasm or "cannot load module" in err))
    return ok, f"out: {out!r}\n  err: {err!r}"


def hot_isolates(exe):
    """A reload with isolates running: each stops, runs the new top level and reload() in a transaction of its own,
    and all commit or all roll back. Here a part that fails in a worker only undoes the reload everywhere (main's
    reload() too), and the next one gives each isolate its own new var and reload() run. Main waits in recv() all
    along, and reloads from there. (Native, and fut-mt.wasm: in fut.wasm, isolates run on one thread, and a reload
    waits until they have ended.)"""
    if exe.name in ("fut.wasm", "fut-small.wasm"):
        return True, "not in fut.wasm"
    head = "var who = \"main\"\nvar reloads = 0\nfn reload() { reloads += 1 }\n"
    rest = ("fn worker(i, c) { who = \"w{i}\"  var last = 0\n"
            "  while true { var v = tick()\n    if v != last { c.send(report(i, v))  last = v }\n    if v == 3 { return }\n    sleep(0.01) } }\n"
            "fn main() { var c = channel(16)\n  for i in 0..3 { spawn worker(i, c) }\n"
            "  for n in 0..6 { print(c.recv()) }\n  print(\"main r{reloads}\") }\n")
    first = head + "fn tick() { return 1 }\nfn report(i, v) { return \"w{i}:v{v}\" }\n" + rest
    bad = (head + "fn fail() { if who != \"main\" { throw \"worker migration failed\" }  return 1 }\nvar boom = fail()\n"
           "fn tick() { return 2 }\nfn report(i, v) { return \"w{i}:v{v}\" }\n" + rest)
    good = head + "var k = 7\nfn tick() { return 3 }\nfn report(i, v) { return \"w{i}:v{v}:k{k}:r{reloads}:{who}\" }\n" + rest
    out, err = live(exe, {"i.fut": first}, [("i.fut", bad), ("i.fut", good)], settle=0.6)
    want = sorted([f"w{i}:v1" for i in range(3)] + [f"w{i}:v3:k7:r1:w{i}" for i in range(3)])
    lines = out.splitlines()
    ok = (sorted(lines[:-1]) == want and lines[-1:] == ["main r1"]
          and "reload failed in isolate" in err and "worker migration failed" in err and "reload rolled back" in err)
    return ok, f"stdout: {out!r}\n  stderr: {err!r}"


def hot_enum(exe):
    """A variant added while running: the reload fails while a match without else misses it, and patches in once
    the match has its arm."""
    prog = ("enum Op { Inc Dec@EXTRA }\n"
            "fn step(o, n) { match o { Inc { return n + 1 } Dec { return n - 1 }@ARM } }\n"
            "fn main() { var last = 0\n"
            "  while true { var v = step(@OP, 5)\n"
            "    if v != last { print(v) last = v }\n"
            "    if v == 10 { return }\n"
            "    sleep(0.01) } }\n")
    def v(extra, arm, op): return prog.replace("@EXTRA", extra).replace("@ARM", arm).replace("@OP", op)
    out, err = live(exe, {"a.fut": v("", "", "Op.Inc")},
                    [("a.fut", v(" Twice", "", "Op.Inc")), ("a.fut", v(" Twice", " Twice { return n * 2 }", "Op.Twice"))])
    ok = out.split() == ["6", "10"] and "match on Op misses Twice" in err
    return ok, f"stdout: {out!r}\n  stderr: {err!r}"


HOT_TESTS = [("new collection fields on existing instances", hot_collection_notice),
             ("an enum's new variant and an exhaustive match", hot_enum),
             ("methods, errors, main restart", hot_methods_and_main),
             ("packages: per-package recompiles, JS modules", hot_packages),
             ("a changed effect declaration takes effect", hot_effects),
             ("a changed result type recompiles callers", hot_result_type),
             ("a function inlined into running optimized code changes", hot_inlined),
             ("a function gains an optional parameter", hot_optional),
             ("a class with optimized methods gains an invariant", hot_invariant),
             ("a method inlined into running optimized code changes", hot_inlined_method),
             ("a function in tier 2 changes: its new body starts nearly hot", hot_warm),
             ("a var's type, from the REPL and changed", hot_var_type),
             ("a failed reload rolls back", hot_reload_rollback),
             ("imports, no-op, hook, stale arity", hot_imports_stale_hook),
             ("live REPL, var reset", hot_repl_and_reset),
             ("code reclamation", hot_reclaim),
             ("isolates: each reloads, all commit or all roll back", hot_isolates)]


def runner_json(exe):
    """`fut test --json` on tests/fixtures/runner.fut: each test's status, the failure details, captured output."""
    r = subprocess.run([*runner(exe), "test", "--json", str(ROOT / "tests" / "fixtures" / "runner.fut")], capture_output=True, text=True, timeout=60)
    recs = [json.loads(l) for l in r.stdout.splitlines() if l.startswith("{")]
    tests = {t["name"]: t for t in recs if t["type"] == "test"}
    status = {n: t["status"] for n, t in tests.items()}
    want = {"passes": "pass", "fails": "fail", "throws": "pass", "nothing thrown": "fail", "pending": "pending", "errors": "error",
            "deep": "fail", "caught failure still fails": "fail", "module": "pass"}
    f, d = tests.get("fails", {}), tests.get("deep", {})
    ok = (status == want and r.returncode == 1 and "main does not run" not in r.stdout
          and f.get("output") == "built\n" and f["expect"]["line"] == 15 and f["expect"]["left"] == {"expr": "c.total()", "value": "6"}
          and tests["nothing thrown"]["expect"]["reason"] == "nothing was thrown"
          and tests["pending"]["reason"].startswith("undefined name 'discount'")
          and tests["errors"]["message"] == "number has no field 'b'"
          and d["expect"]["diff"] == {"at": ".items[0].qty", "what": "3 vs 4"}
          and recs[-1] == {**recs[-1], "type": "summary", "passed": 3, "failed": 4, "errors": 1, "pending": 1})
    return ok, f"rc={r.returncode} statuses: {status}\n  stdout: {r.stdout[-1500:]!r}\n  stderr: {r.stderr[-500:]!r}"


def runner_parallel(exe):
    if exe.suffix == ".wasm":
        return True, ""
    with tempfile.TemporaryDirectory() as tmp:
        d = Path(tmp)
        (d / "fut.pkg").write_text("name jobs\n")
        (d / "fut.test").write_text("jobs 4\nnative-libraries on-call\n")
        def run(*args):
            return subprocess.run([str(exe), "test", "--json", *args], cwd=d, capture_output=True, text=True, timeout=15)
        suite = d / "jobs.fut"
        suite.write_text('extern fn strlen(str): long !\nextern fn abort()\nvar n=0\n'
                         'test "slow" { sleep(0.04) n=1 expect n==1 }\n'
                         'test "untouched" { expect n==0 }\n'
                         'test "effect" { exec(["/bin/sh","-c","echo once >> marker"]) print("captured") expect strlen("ab")==2 }\n'
                         'test "crash" { abort() }\ntest "hang" { while true {} }\n'
                         'test "after" { expect strlen("x")==1 }\ntest "pending" { expect todoFn() }\n')
        result = run("--timeout", "1", "jobs.fut")
        rows = [json.loads(line) for line in result.stdout.splitlines() if line.startswith("{")]
        reports = [t for t in rows if t["type"] == "test"]
        ok = (result.returncode == 1 and [(t["name"], t["status"]) for t in reports] ==
              [("slow","pass"), ("untouched","pass"), ("effect","pass"), ("crash","error"), ("hang","error"),
               ("after","pass"), ("pending","pending")] and reports[2]["output"] == "captured\n"
              and "crashed" in reports[3]["message"] and "timed out" in reports[4]["message"]
              and (d / "marker").read_text().splitlines() == ["once"])
        # A missing binding fails before any test runs, even if nothing calls it.
        suite.write_text('extern fn fut_missing_parallel_test_symbol()\ntest "unused" { expect true }\n')
        binding = run("jobs.fut")
        ok = ok and binding.returncode == 2 and "no C function" in binding.stdout
        suite.write_text('extern fn strlen(str): long !\ntest "seed" { expect strlen("ok")==2 }\n')
        multi = run("jobs.fut", "jobs.fut")
        ok = ok and multi.returncode == 0 and multi.stdout.count('"status":"pass"') == 2
        return ok, f"{result.stdout} {result.stderr}\n{binding.stdout} {binding.stderr}\n{multi.stdout} {multi.stderr}"


def runner_text(exe):
    """`fut test` (text) with a filter; a compile error; tests first: all pending, then all passing; todo() bodies."""
    d = ROOT / "build" / "spec"
    d.mkdir(parents=True, exist_ok=True)
    spec = 'test "doubles" { expect double(2) == 4 }\ntest "halves" { expect half(4) == 2 }\n'
    (d / "s.fut").write_text(spec)
    run = lambda *a: subprocess.run([*runner(exe), "test", *a], capture_output=True, text=True, timeout=60)
    a = run(str(d / "s.fut"))
    (d / "s.fut").write_text("fn double(n) { return n * 2 }\nfn half(n) { return n / 2 }\n" + spec)
    b, c = run(str(d / "s.fut")), run("--filter", "dou", str(d / "s.fut"))
    (d / "s.fut").write_text('test "x" { expect 1 == }\n')
    e = run("--json", str(d / "s.fut"))
    err = json.loads(e.stdout.splitlines()[0]) if e.stdout.startswith("{") else {}
    ok = (a.returncode == 1 and sum(l.startswith("pending ") for l in a.stdout.splitlines()) == 2 and "2 tests: 0 passed, 2 pending" in a.stdout
          and b.returncode == 0 and b.stdout.startswith("ok      doubles\nok      halves\n2 tests: 2 passed")
          and c.stdout.startswith("ok      doubles\n1 test: 1 passed")
          and e.returncode == 2 and err.get("type") == "compile_error" and err.get("line") == 1 and err.get("message") == "unexpected '}'")
    # a function whose body is todo() is pending: its signature and contract are written, its code isn't yet
    (d / "s.fut").write_text('class Box {\n  fn open()\n    requires true\n  {\n    todo()\n  }\n}\nfn triple(n)\n  ensures result == n * 3\n{ todo() }\n'
                             'test "t" { expect throws { triple(1) } == "triple() is not implemented yet" }\n')
    p = run(str(d / "s.fut"))
    ok = ok and p.returncode == 1 and p.stdout.startswith(
        "ok      t\npending Box.open() (s.fut:2): Box.open() is not implemented yet\npending triple() (s.fut:8): triple() is not implemented yet\n")
    # A feature and its tests can have the same filename.
    (d / "tests").mkdir(exist_ok=True)
    (d / "tests" / "s.fut").write_text('test "nested" { expect false }\n')
    (d / "s.fut").write_text('import "./tests/s.fut" as specs\n')
    nested = run(str(d / "s.fut"))
    ok = ok and nested.returncode == 1 and "(tests/s.fut:1)\n  tests/s.fut:1: expect false" in nested.stdout
    return ok, f"pending run: {a.stdout!r}\n  passing run: {b.stdout!r}\n  filtered: {c.stdout!r}\n  compile error: {e.stdout!r}\n  specs: {p.stdout!r}\n  nested: {nested.stdout!r}"


def runner_api(exe):
    """Interfaces: `fut test` fails until `fut api` writes the .api file, then again when a pub signature changes
    (text and JSON, with the declarations removed and added); private edits and comments elsewhere don't count."""
    d = ROOT / "build" / "api"
    shutil.rmtree(d, ignore_errors=True), d.mkdir(parents=True)
    lib = "// Squares a number.\npub fn sq(x) { return x * x }\nfn helper() { return 1 }\npub class P {\n  var x = 0\n  fn init(x) { self.x = x }\n}\n"
    (d / "lib.fut").write_text(lib)
    (d / "main.fut").write_text('import "lib.fut"\ntest "sq" { expect sq(3) == 9 }\n')
    run = lambda *a: subprocess.run([*runner(exe), *a], capture_output=True, text=True, timeout=60)
    main = str(d / "main.fut")
    a = run("test", main)
    w = run("api", main)
    api = (d / "lib.api").read_text() if (d / "lib.api").exists() else ""
    b = run("test", main)
    (d / "lib.fut").write_text(lib.replace("fn helper()", "fn helper(y)"))  # private: not part of the interface
    c = run("test", main)
    (d / "lib.fut").write_text(lib.replace("pub fn sq(x) { return x * x }", "pub fn sq(x, y) { return x * y }"))
    (d / "main.fut").write_text('import "lib.fut"\ntest "sq" { expect sq(3, 3) == 9 }\n')
    e, j, k = run("test", main), run("test", "--json", main), run("api", "--check", main)
    rec = next((json.loads(l) for l in j.stdout.splitlines() if '"type":"api"' in l), {})
    ok = (a.returncode == 1 and "API     lib.fut: has pub declarations but no lib.api yet" in a.stdout
          and w.returncode == 0 and "wrote lib.api" in w.stdout
          and "// Squares a number.\npub fn sq(x)\n" in api and "pub class P {\n  var x = 0\n  fn init(x)\n}" in api and "helper" not in api
          and b.returncode == 0 and "API" not in b.stdout and c.returncode == 0
          and e.returncode == 1 and "its public interface changed" in e.stdout and "  - fn sq(x)\n  + fn sq(x, y)\n" in e.stdout
          and rec.get("status") == "changed" and rec.get("removed") == ["fn sq(x)"] and rec.get("added") == ["fn sq(x, y)"]
          and k.returncode == 1 and "- fn sq(x)" in k.stdout)
    (d / "lib.fut").write_text(lib.replace("pub fn sq(x)", "pub fn sq(x: num): num"))  # a type is part of the interface
    (d / "main.fut").write_text('import "lib.fut"\ntest "sq" { expect sq(3) == 9 }\n')
    t = run("test", main)
    ok = ok and t.returncode == 1 and "  - fn sq(x)\n  + fn sq(x: num): num\n" in t.stdout
    run("api", main)  # so are effects: adding io to a pub function changes its interface
    (d / "lib.fut").write_text(lib.replace("pub fn sq(x)", "pub fn sq(x: num): num ! io"))
    fx = run("test", main)
    ok = ok and fx.returncode == 1 and "  - fn sq(x: num): num\n  + fn sq(x: num): num ! io\n" in fx.stdout
    t = fx
    enum = lib + "pub enum Op {\n  Add(x: num)\n  Neg\n}\n"  # an enum lists its variants; a new one is a change
    (d / "lib.fut").write_text(enum), run("api", main)
    api = (d / "lib.api").read_text()
    (d / "lib.fut").write_text(enum.replace("  Neg\n", "  Neg\n  Mul(x, y)\n"))
    en = run("test", main)
    ok = ok and "pub enum Op {\n  Add(x: num)\n  Neg\n}" in api and en.returncode == 1 and "  + Op variant Mul(x, y)\n" in en.stdout
    t = en
    return ok, f"missing: {a.stdout!r}\n  api: {w.stdout!r} -> {api!r}\n  after: {b.stdout!r}\n  private edit: {c.stdout!r}\n  changed: {e.stdout!r}\n  json: {j.stdout!r}\n  check: {k.stdout!r}\n  typed: {t.stdout!r}"


def tree(d, files):  # write files {relative path: text} under d, afresh
    shutil.rmtree(d, ignore_errors=True)
    for name, text in files.items():
        (d / name).parent.mkdir(parents=True, exist_ok=True)
        (d / name).write_text(text)


PKG_TREE = {
    "app/fut.pkg": "name app\ndep geom ../geom\n",
    "app/main.fut": 'import "geom"\nimport "geom" as g\nvar v = geom.Vec(3, 4)\nprint(v.len())\nprint(g.area(2))\nprint(geom.unit().x)\n',
    "geom/fut.pkg": "// shapes\nname geom\nversion 0.3.0\n",
    "geom/geom.fut": 'pub import "./vec.fut"\nimport "./util.fut"\npub fn area(r) { return sq(r) * 3 }\nfn hidden() { return 1 }\n',
    "geom/vec.fut": "pub class Vec {\n  fn init(x, y) { self.x = x self.y = y }\n  fn len() { return sqrt(self.x * self.x + self.y * self.y) }\n}\npub fn unit() { return Vec(1, 0) }\n",
    "geom/util.fut": "pub fn sq(x) { return x * x }\n",
}


def runner_packages(exe):
    """Packages: imports by name, the root file's surface (with re-exports), what a dependency can't see, the
    boundary and cycle errors, and one .api per package whose breaking changes (contracts too) need a version bump."""
    d = ROOT / "build" / "pkg"
    tree(d, PKG_TREE)
    run = lambda *a: subprocess.run([*runner(exe), *a], capture_output=True, text=True, timeout=60)
    main, e = str(d / "app" / "main.fut"), d / "app" / "e.fut"
    def err(src, *setup):
        for f, t in setup:
            (d / f).write_text(t)
        e.write_text(src)
        return run(str(e)).stderr
    r = run(main)
    errs = [err('import "geom"\nprint(geom.sq(2))\n'), err('import "geom"\nprint(geom.hidden())\n'),
            err('import "../geom/util.fut"\n'), err('import "nope"\n'),
            err('import "geom"\nvar secret = 1\nprint(geom.area(1))\n', ("geom/util.fut", PKG_TREE["geom/util.fut"] + "pub fn peek() { return secret }\n")),
            err('import "geom"\n', ("geom/util.fut", PKG_TREE["geom/util.fut"]), ("geom/fut.pkg", PKG_TREE["geom/fut.pkg"] + "dep app ../app\n"),
                ("geom/vec.fut", 'import "app"\n' + PKG_TREE["geom/vec.fut"]))]
    tree(d, PKG_TREE)
    loose = d / "loose.fut"
    loose.write_text('import "geom"\n')
    errs.append(run(str(loose)).stderr)
    want = ["is pub inside package geom but not part of its interface: only what geom.fut makes pub (or re-exports with pub import) is [not-in-interface]", "package geom has no 'hidden' in its interface",
            "is in package geom: import it by name", "package app does not list 'nope'", "not the program's",
            "packages can't depend on each other in a cycle: app -> geom -> app", "is in no package"]
    a = run("api", main)
    api = (d / "geom" / "geom.api").read_text() if (d / "geom" / "geom.api").exists() else ""
    t = run("test", main)
    (d / "geom" / "vec.fut").write_text(PKG_TREE["geom/vec.fut"].replace("pub fn unit", "fn unit"))
    (d / "app" / "main.fut").write_text(PKG_TREE["app/main.fut"].replace("print(geom.unit().x)\n", ""))
    b, held = run("test", main), run("api", main)
    (d / "geom" / "fut.pkg").write_text(PKG_TREE["geom/fut.pkg"].replace("0.3.0", "0.4.0"))
    w = run("api", main)
    # contracts are part of the interface: adding an ensures is compatible, adding a requires is breaking
    geom = (d / "geom" / "geom.fut").read_text()
    (d / "geom" / "geom.fut").write_text(geom.replace("pub fn area(r) {", "pub fn area(r)\n  ensures result >= 0\n{"))
    ens = run("api", main)
    ensApi = (d / "geom" / "geom.api").read_text()
    (d / "geom" / "geom.fut").write_text(geom.replace("pub fn area(r) {", "pub fn area(r)\n  requires r >= 0\n  ensures result >= 0\n{"))
    req = run("test", main)
    # a function gaining optional parameters at its end takes every call it did: compatible
    (d / "geom" / "geom.fut").write_text(geom.replace("pub fn area(r) {", "pub fn area(r, scale?)\n  ensures result >= 0\n{"))
    wide = run("api", main)
    ok = (r.stdout.splitlines() == ["5", "12", "1"] and all(x in y for x, y in zip(want, errs))
          and a.returncode == 0 and "package geom 0.3.0" in api and "pub fn unit()" in api and "pub class Vec {" in api
          and "sq" not in api and "hidden" not in api and not (d / "app" / "main.api").exists() and t.returncode == 0
          and b.returncode == 1 and "set 'version 0.4.0'" in b.stdout and held.returncode == 1 and "not writing" in held.stdout
          and w.returncode == 0 and "package geom 0.4.0" in (d / "geom" / "geom.api").read_text()
          and ens.returncode == 0 and "+ area() ensures result >= 0" in ens.stdout and "pub fn area(r)\n  ensures result >= 0\n" in ensApi
          and req.returncode == 1 and "strengthened a contract" in req.stdout and "set 'version 0.5.0'" in req.stdout
          and "  + area() requires r >= 0" in req.stdout
          and wide.returncode == 0 and "pub fn area(r, scale?)" in (d / "geom" / "geom.api").read_text())
    return ok, (f"run: {r.stdout!r} {r.stderr!r}\n  errors: {errs!r}\n  api: {a.stdout!r} {api!r}\n  breaking: {b.stdout!r} {held.stdout!r}\n  bumped: {w.stdout!r}"
                f"\n  ensures added: {ens.stdout!r} {ensApi!r}\n  requires added: {req.stdout!r}\n  optional added: {wide.stdout!r}")


def runner_map(exe):
    """fut map: packages, files and declarations with line ranges (contracts take no room); --pub (the interface), --json, a filter."""
    d = ROOT / "build" / "map"
    tree(d, PKG_TREE)
    run = lambda *a: subprocess.run([*runner(exe), "map", *a], capture_output=True, text=True, timeout=60)
    main = str(d / "app" / "main.fut")
    t, p, j, f, none = run(main), run("--pub", main), run("--json", main), run(main, "geom"), run(main, "nothing")
    recs = [json.loads(l) for l in j.stdout.splitlines() if l.startswith("{")]
    area = next((r for r in recs if r.get("name") == "area"), {})
    (d / "geom" / "geom.fut").write_text(PKG_TREE["geom/geom.fut"].replace("pub fn area(r) {", "pub fn area(r)\n  requires r >= 0\n{"))
    (d / "geom" / "vec.fut").write_text(PKG_TREE["geom/vec.fut"].replace("pub class Vec {\n", "pub class Vec {\n  invariant self.x != nil\n"))
    marked = run(main, "geom").stdout  # contracts take no room: the map shows declarations only
    recs2 = [json.loads(l) for l in run("--json", main).stdout.splitlines() if l.startswith("{")]
    tree(d, PKG_TREE)
    ln = next((r for r in recs if r.get("name") == "len"), {})
    hashes = lambda rs: {r["name"]: r.get("hash") for r in rs if "hash" in r}
    h1, h2 = hashes(recs), hashes(recs2)  # a declaration's hash changes with its text, not with where it is
    deeps = lambda rs: {r["name"]: r.get("deep") for r in rs if "deep" in r}
    d1, d2 = deeps(recs), deeps(recs2)  # and its deep hash with its text or what it calls
    ok = (t.returncode == 0 and "pkg app 0.0.0  // fut.pkg" in t.stdout and "pkg geom 0.3.0  // ../geom/fut.pkg" in t.stdout
          and "  geom.fut  // root" in t.stdout and "    fn hidden()" in t.stdout and "      fn len()" in t.stdout
          and "pub class Vec  // 1-4" in t.stdout.replace("   ", " ").replace("  //", "  //")
          and "hidden" not in p.stdout and "util.fut" not in p.stdout and "pub fn area(r)" in p.stdout
          and area.get("package") == "geom" and area.get("line") == 3 and area.get("pub") is True
          and ln.get("in") == "Vec" and ln.get("line") == 3 and ln.get("end") == 3
          and "pkg app" not in f.stdout and "pkg geom" in f.stdout and none.returncode == 1
          and re.search(r"pub fn area\(r\) +// 3-5\n", marked) and "does" not in t.stdout + j.stdout and re.search(r"pub class Vec +// 1-5\n", marked) and "invariant" not in marked
          and len(h1.get("area") or "") == 12 and h1["area"] != h2.get("area") and h1.get("len") == h2.get("len") and h1.get("hidden") == h2.get("hidden")
          and len(d1.get("area") or "") == 12 and d1["area"] != d2.get("area") and d1.get("hidden") == d2.get("hidden"))
    return ok, f"deep: {d1!r} {d2!r}\n  text: {t.stdout!r}\n  pub: {p.stdout!r}\n  json: {j.stdout[:400]!r}\n  filtered: {f.stdout!r}\n  contracts marked: {marked!r}"


def runner_map_budget(exe):
    """fut map within a token budget (--budget; 2.3 characters a token, a run of spaces as one): all of it if it fits, else top-level declarations (members
    counted), else files, else packages, with a note saying so; and names to show: several, exact ones first (saying which
    names they hid), else every name a term is part of, else a name with its letters in order; globs; a note for a term that matches nothing.
    A program that doesn't compile is mapped from its source (the files its imports reach), with a note saying so."""
    d = ROOT / "build" / "mapbudget"
    tree(d, {**PKG_TREE, "solo.fut": "fn draw() { }\nfn drawAll() { }\nclass Pen {\n  var ink = 0\n  fn draw() { }\n}\n"})
    run = lambda *a: subprocess.run([*runner(exe), "map", *a], capture_output=True, text=True, timeout=60)
    main = str(d / "app" / "main.fut")
    tokens = lambda out: (len(re.sub(" +", " ", out)) * 10 + 22) // 23  # as fut map counts them
    body = lambda out: "".join(l for l in out.splitlines(True) if not l.startswith("// the whole map") and not l.startswith("// For more"))
    full, nolimit = run(main), run("--budget", "0", main)
    top = run("--budget", str(tokens(full.stdout) - 1), main)
    files = run("--budget", str(tokens(body(top.stdout)) - 1), main)
    pkgs, tiny = run("--budget", str(tokens(body(files.stdout)) - 1), main), run("--budget", "1", main)
    two, member, part = run(main, "len", "hidden"), run(main, "Vec.len"), run(main, "uni")
    letters, glob, some = run(main, "hddn"), run(main, "*it"), run(main, "len", "zzz")
    exact, js = run(str(d / "solo.fut"), "draw"), run("--json", main, "len")
    (d / "geom" / "util.fut").write_text("pub fn sq(x) { return x * }\n")  # it doesn't compile: the map is read from the source
    broken, brokenPub, brokenJson = run(main), run("--pub", main), run("--json", main)
    tree(d, PKG_TREE)
    recs = [json.loads(l) for l in js.stdout.splitlines() if l.startswith("{")]
    ok = (full.stdout == nolimit.stdout and not full.stdout.startswith("//")
          and "shows top-level declarations" in top.stdout and re.search(r"pub class Vec +// 1-4, 2 methods\n", top.stdout) and "fn len()" not in top.stdout
          and 'import "./util.fut"' not in top.stdout and 'pub import "./vec.fut"' in top.stdout
          and "shows files only" in files.stdout and re.search(r"  geom.fut  // root, 4 lines, 4 declarations\n", files.stdout) and "fn " not in files.stdout
          and "shows packages only" in pkgs.stdout and "pkg geom 0.3.0  // ../geom/fut.pkg, 3 files, 10 lines, " in pkgs.stdout and ".fut  //" not in pkgs.stdout
          and "and still doesn't fit" in tiny.stdout and "and still" not in pkgs.stdout
          and "fn len()" in two.stdout and "fn hidden()" in two.stdout and "pub class Vec" in two.stdout and "area" not in two.stdout and "fn init" not in two.stdout
          and "fn len()" in member.stdout and "pub class Vec" in member.stdout and "init" not in member.stdout
          and "pub fn unit()" in part.stdout and "len" not in part.stdout
          and "letters in order" in letters.stdout and "fn hidden()" in letters.stdout and "area" not in letters.stdout
          and "fn init(x, y)" in glob.stdout and "pub fn unit()" in glob.stdout and "len" not in glob.stdout
          and some.returncode == 0 and "// nothing matches 'zzz'" in some.stdout and "fn len()" in some.stdout
          and re.search(r"fn draw\(\) +// 1\n", exact.stdout) and re.search(r"fn draw\(\) +// 5\n", exact.stdout) and "fn drawAll()" not in exact.stdout
          and "1 more name contains 'draw' (*draw* shows them): drawAll" in exact.stdout and "var ink" not in exact.stdout
          and {r.get("name") for r in recs if r["type"] in ("class", "method")} == {"Vec", "len"}
          and (exe.suffix == ".wasm" or broken.returncode == 0 and broken.stdout.startswith("// it doesn't compile (fut check ") and "util.fut:1:" in broken.stderr
          and broken.stdout.split("\n", 1)[1] == full.stdout
          and "util.fut" not in brokenPub.stdout and "hidden" not in brokenPub.stdout and "pub fn area(r)" in brokenPub.stdout
          and "read from the source alone" in brokenJson.stderr and all(l.startswith("{") for l in brokenJson.stdout.splitlines())))  # (native: fut check's compile)
    return ok, (f"top: {top.stdout!r}\n  files: {files.stdout!r}\n  packages: {pkgs.stdout!r}\n  tiny: {tiny.stdout!r}\n  two: {two.stdout!r}\n  member: {member.stdout!r}"
                f"\n  part: {part.stdout!r}\n  letters: {letters.stdout!r}\n  glob: {glob.stdout!r}\n  some: {some.stdout!r}\n  exact: {exact.stdout!r}\n  json: {js.stdout!r}"
                f"\n  broken: {broken.stdout!r} {broken.stderr!r}\n  broken --pub: {brokenPub.stdout!r}\n  full: {full.stdout!r}")


EFFECTS_SRC = """effect Log { fn log(m: str) }
class Hero {
  var hp: num = 10
  fn hit(n: num) { self.hp -= n }
  fn shout() { print("ow") }
}
class Boss : Hero {
  override fn shout() { print("ROAR") Log.log("roared") }
}
fn add(a, b) { return a + b }
fn says(h) { h.shout() }
fn tick(h: Hero) { h.shout() h.hit(1) }
fn apply(xs, f) { for x in xs { f(x) } }
fn shows() { apply([1], fn(x) { print(x) }) }
fn passOn(g) { apply([1], g) }
fn stored(m) { m.cb() }
fn later() { fn helper() { return clock() } return helper() }
fn quiet() ! { }
fn roll() { quiet() return random() }
fn captured() { handle { print("x") } with print(t) { } }
fn sends(c) { c.send(1) }
fn spawner() { return spawn add(1, 2) }
"""


def runner_map_effects(exe):
    """fut map --effects: what each function that declares no effects does, followed through its calls: its own operations and
    its lambdas', the fns and methods it calls (a known class's, or every class's method of that name: "may"), the
    parameters it calls (what f does), and calls of values it can't follow."""
    d = ROOT / "build" / "mapeff"
    tree(d, {"eff.fut": EFFECTS_SRC})
    t = subprocess.run([*runner(exe), "map", "--effects", str(d / "eff.fut")], capture_output=True, text=True, timeout=60)
    j = subprocess.run([*runner(exe), "map", "--json", "--effects", str(d / "eff.fut")], capture_output=True, text=True, timeout=60)
    recs = {r["name"]: r for r in (json.loads(l) for l in j.stdout.splitlines() if l.startswith("{")) if r.get("type") in ("fn", "method")}
    want = {"hit(n: num)": "does nothing", "shout()": "does io", "override fn shout()": "does io, Log", "add(a, b)": "does nothing",
            "says(h)": "does nothing; .shout() may do io, Log", "tick(h: Hero)": "does io, Log", "apply(xs, f)": "does what f does",
            "shows()": "does io", "passOn(g)": "does what g does", "stored(m)": "does what it calls through values", "later()": "does clock",
            "roll()": "does random", "captured()": "does nothing", "sends(c)": "does chan", "spawner()": "does spawn"}
    lines = t.stdout.splitlines()
    said = lambda k: next((m.group(1) for l in lines if (m := re.search(re.escape(k) + r" +// \d+(?:-\d+)?, (.*)$", l))), None)
    got = {k: said(k) for k in want}
    ok = (got == want and not re.search(r"quiet\(\) ! +//.*does", t.stdout)
          and recs.get("apply", {}).get("doesWhatParams") == ["f"] and recs.get("says", {}).get("mayDo") == ["io", "Log"]
          and recs.get("says", {}).get("mayVia") == ["shout"] and recs.get("stored", {}).get("callsValues") is True and "does" not in recs.get("quiet", {"does": 1}))
    return ok, f"got: {got!r}\n  text: {t.stdout!r}"


def runner_modules(exe):
    """Foreign modules in a package: on wasm, a JS module (data copied, functions as callbacks, JS objects as
    handles, Promises suspending the caller, exceptions as fut errors) and a wasm module, called from spawned
    isolates too (in fut-mt.wasm, on other threads, each with the module loaded itself); a module declared main
    (fut.pkg), which Node runs where it is called; natively, a C library, and a JS-only module's stub (it compiles; a call raises)."""
    d = ROOT / "build" / "mods"
    wasmb = bytes.fromhex("0061736d01000000011203" "60027f7f017f60027c7c017c60017e017e" "030403000102" "071303036164640000036d756c00010364626c0002"
                          "0a1903" "0700200020016a0b070020002001a20b0700200020007c0b")
    js = ("export const info = (m) => ({ keys: Object.keys(m), n: m.n * 2, list: [1, [2]], ok: true, none: null });\n"
          "export const mapWith = (xs, f) => xs.map((x) => f(x));\n"
          "export const later = (v) => new Promise((r) => setTimeout(() => r(v), 10));\n"
          "export const boom = () => { throw new Error('kaboom'); };\n"
          "class Counter { n = 0; inc() { return ++this.n; } }\n"
          "export const counter = () => new Counter();\nexport const bump = (c) => c.inc();\n")
    tree(d, {"app/fut.pkg": "name app\njs util ./util.js\njs page ./page.js main\nwasm m ./m.wasm\nc libm libm.dylib\n", "app/util.js": js,
             "app/page.js": "export const where = () => 'here';\n", "bad/fut.pkg": "name bad\njs x ./x.js page\n", "bad/bad.fut": "print(1)\n"})
    (d / "app" / "m.wasm").write_bytes(wasmb)
    run = lambda f: subprocess.run([*runner(exe), str(d / "app" / f)], capture_output=True, text=True, timeout=60)
    if exe.suffix != ".wasm":
        (d / "app" / "c.fut").write_text("extern libm fn cbrt(num): num\nprint(cbrt(27))\n")
        (d / "app" / "j.fut").write_text("extern util fn info(any): any\nprint(\"compiled\")\ninfo(1)\n")  # a stub: raises when called
        c, j = run("c.fut"), run("j.fut")
        ok = (c.stdout == "3\n" and j.returncode != 0 and j.stdout == "compiled\n"
              and "util.info() is JavaScript (package app's util.js), which only the wasm build loads" in j.stderr and "add a C version" in j.stderr)
        return ok, f"c: {c.stdout!r} {c.stderr!r}\n  js: {j.stderr!r}"
    (d / "app" / "main.fut").write_text(
        "extern util fn info(any): any\nextern util fn mapWith(any, fn): any\nextern util fn later(any): any\n"
        "extern util fn boom(): void\nextern util fn counter(): any\nextern util fn bump(any): num\n"
        "extern m fn add(int, int): int\nextern m fn dbl(long): long\n"
        'print(info({"n": 21, "s": "x"}))\nprint(mapWith([1, 2], fn(x) { return x * 10 }))\nprint(later([true, nil]))\n'
        'try { boom() } catch e { print(e) }\nvar c = counter()\nbump(c)\nprint(bump(c))\nprint(c)\n'
        "print(add(2, 3))\nprint(dbl(4000000000))\n")
    (d / "app" / "iso.fut").write_text(
        "extern util fn info(any): any\nextern util fn mapWith(any, fn): any\nextern util fn later(any): any\n"
        "extern util fn counter(): any\nextern util fn bump(any): num\nextern page fn where(): str\nextern m fn add(int, int): int\n"
        "fn work(k) {\n  var c = counter()\n  bump(c)\n"
        '  return [info({"n": k})["n"], mapWith([k], fn(x) { return x + 1 }), later(k), bump(c), where(), add(k, 1)]\n}\n'
        "fn main() {\n  var ts = []\n  for k in 0..4 { ts.push(spawn work(k)) }\n  for t in ts { print(t.join()) }\n}\n")
    r, i, bad = run("main.fut"), run("iso.fut"), subprocess.run([*runner(exe), str(d / "bad" / "bad.fut")], capture_output=True, text=True, timeout=60)
    want = ['{keys: ["n", "s"], n: 42, list: [1, [2]], ok: true, none: nil}', "[10, 20]", "[true, nil]",
            "boom(): kaboom", "2", "<js value>", "5", "8000000000"]
    iwant = [f'[{2 * k}, [{k + 1}], {k}, 2, "here", {k + 1}]' for k in range(4)]
    ok = r.stdout.splitlines() == want and i.stdout.splitlines() == iwant and "js <name> <file> [main]" in bad.stderr
    return ok, f"got: {r.stdout!r}\n  stderr: {r.stderr!r}\n  isolates: {i.stdout!r} {i.stderr!r}\n  bad: {bad.stderr!r}"


def runner_std(exe):
    """import "std/x" needs no dep line, from a package or not; std/x and a package x of the program's own coexist;
    std's contracts aren't property-tested in programs that use it; an extern declared ! performs nothing."""
    d = ROOT / "build" / "stdcase"
    tree(d, {
        "loose.fut": 'import "std/strings"\nimport "std/math" as m\nprint(strings.upper("ok"))\nfn f(): num ! { return m.pow(2, 3) }\nprint(f())\n',
        "app/fut.pkg": "name app\ndep strings ../strings\n",
        "app/main.fut": 'import "strings"\nimport "std/strings" as s\nprint(strings.mine() + s.upper("x"))\n',
        "strings/fut.pkg": "name strings\n",
        "strings/strings.fut": 'pub fn mine() { return "mine" }\n',
        "t.fut": 'import "std/lists"\ntest "t" { expect lists.sort([2, 1]) == [1, 2] }\n',
        "bad.fut": 'import "std/nope"\n',
        "io.fut": 'extern fn hypot(num, num): num\nfn f(): num ! { return hypot(3, 4) }\nprint(f())\n',
    })
    run = lambda *a: subprocess.run([*runner(exe), *a], capture_output=True, text=True, timeout=60)
    a, b, t, bad, io = run(str(d / "loose.fut")), run(str(d / "app" / "main.fut")), run("test", str(d / "t.fut")), run(str(d / "bad.fut")), run(str(d / "io.fut"))
    ok = (a.stdout == "OK\n8\n" and b.stdout == "mineX\n" and t.returncode == 0 and "1 test: 1 passed" in t.stdout
          and "no standard library package 'std/nope'" in bad.stderr and "performs io" in io.stderr)
    return ok, f"loose: {a.stdout!r} {a.stderr!r}\n  app: {b.stdout!r} {b.stderr!r}\n  test: {t.stdout!r}\n  bad: {bad.stderr!r}\n  io: {io.stderr!r}"


def runner_args(exe):
    """args(): what follows the program's file (after --, flags too); listDir(): a directory's entries, sorted."""
    d = ROOT / "build" / "argstest"
    (d / "dir" / "sub").mkdir(parents=True, exist_ok=True)
    for n in ("b.txt", "a.fut"):
        (d / "dir" / n).write_text("")
    f = d / "main.fut"
    f.write_text(f'print(args())\nprint(listDir("{d / "dir"}"))\nprint(listDir("{d / "none"}"))\n')
    got = [subprocess.run([*runner(exe), str(f), *a], capture_output=True, text=True, timeout=60) for a in
           (["x", "--y", "z w"], ["--", "-v"], [])]
    want = ['["x", "--y", "z w"]\n["a.fut", "b.txt", "sub"]\nnil\n', '["-v"]\n', '[]\n']
    bad = [f"{r.args[-3:]}: {r.stdout + r.stderr!r}" for r, w in zip(got, want) if r.returncode or not r.stdout.startswith(w)]
    return not bad, "\n  ".join(bad)


def runner_files(exe):
    """fileInfo, makeDir, removeFile, appendFile, realPath, cwd; readLine (spawned and cancelled too); printErr; exit."""
    d = ROOT / "build" / "filestest"
    shutil.rmtree(d, ignore_errors=True)
    d.mkdir(parents=True)
    f = d / "main.fut"
    f.write_text(f'''var d = "{d}"
print(cwd() == realPath(d))
makeDir(d + "/a/b/c")
makeDir(d + "/a/b/c")
print(fileInfo(d + "/a/b").kind, fileInfo(d + "/nope"))
appendFile(d + "/x/log", "1\\n")
appendFile(d + "/x/log", "2\\n")
var i = fileInfo(d + "/x/log")
print(readFile(d + "/x/log") == "1\\n2\\n", i.kind, i.size, i.modified > 1.7e9)
print(realPath(d + "/a/../x/log") == realPath(d) + "/x/log", realPath(d + "/nope"))
print(removeFile(d + "/x/log"), removeFile(d + "/x/log"))
try {{ removeFile(d + "/a") }} catch e {{ print("full") }}
try {{ makeDir(d + "/main.fut/z") }} catch e {{ print("not a dir") }}
print(readLine())
var t = spawn readLine()
print(waitAny([t], 0.3))
t.cancel()
print(readLine(), readLine(), readLine())
print("bye")
printErr("to stderr")
exit(3)
print("not here")
''')
    script = f"import time; print('one\\r'); import sys; sys.stdout.flush(); time.sleep(1); print('two\\nlast', end='')"
    feed = subprocess.Popen([sys.executable, "-c", script], stdout=subprocess.PIPE)
    r = subprocess.run([*runner(exe), str(f)], stdin=feed.stdout, capture_output=True, text=True, timeout=60, cwd=d)
    feed.wait()
    want = ("true\ndir nil\ntrue file 4 true\ntrue nil\ntrue false\nfull\nnot a dir\none\nnil\ntwo last nil\nbye\n")
    return r.returncode == 3 and r.stdout == want and r.stderr == "to stderr\n", f"code {r.returncode}: {r.stdout + r.stderr!r}"


def runner_procs(exe):
    """startProcess readOutput waitProcess killProcess processId, waitSignal; exec's env, u8s input and writeFile of a u8s."""
    d = ROOT / "build" / "procstest"
    shutil.rmtree(d, ignore_errors=True)
    d.mkdir(parents=True)
    f = d / "main.fut"
    f.write_text(f'''writeFile("{d}/bin", u8s([0, 1, 255]))
print(u8s(readFile("{d}/bin")), exec({{cmd: ["wc", "-c"], input: u8s([1, 0, 2])}}).out.trim())
print(exec({{cmd: ["/bin/sh", "-c", "echo $A.$HOME"], env: {{A: "x"}}}}).out)
var pid = startProcess({{cmd: ["/bin/sh", "-c", "echo one; sleep 0.3; echo two >&2; sleep 0.3; printf three"]}})
var seen = []
while true {{ var o = readOutput(pid) if o == nil {{ break }} seen.push(o) }}
print(seen, waitProcess(pid))
var g = startProcess({{cmd: ["/bin/sh", "-c", "sleep 30 & sleep 30"], group: true}})
var t = spawn readOutput(g)
var w = spawn waitProcess(g)
print(waitAny([t, w], 0.3), killProcess(-g, "SIGTERM"), w.join(), t.join(), killProcess(g, 0))
print(processId() > 0, killProcess(999999, 0))
var s = spawn waitSignal(["SIGUSR1", "SIGTERM"])
print(waitAny([s], 0.2))
exec(["kill", "-TERM", str(processId())])
print(s.join())
exec(["kill", "-USR1", str(processId())])
print(waitSignal(["SIGUSR1"]))
try {{ waitSignal(["SIGKILL"]) }} catch e {{ print(e) }}
try {{ startProcess(["{d}/nope"]) }} catch e {{ print(e) }}
''')
    r = subprocess.run([*runner(exe), str(f)], capture_output=True, text=True, timeout=60, cwd=d)
    want = ("u8s[0, 1, 255] 3\nx.\n\n"
            "[{out: \"one\\n\", err: \"\"}, {out: \"\", err: \"two\\n\"}, {out: \"three\", err: \"\"}] {code: 0, signal: nil}\n"
            "nil true {code: nil, signal: \"SIGTERM\"} nil false\ntrue false\nnil\nSIGTERM\nSIGUSR1\n"
            "waitSignal(): SIGKILL can't be caught\n"
            f"startProcess(): could not start '{d}/nope': No such file or directory\n")
    return r.returncode == 0 and r.stdout == want, f"code {r.returncode}: {r.stdout + r.stderr!r}"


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


def runner_spec(exe):
    """docs/spec.md is executable: each ```fut block must pass `fut test` (its top-level expects are assertions)."""
    bad, d = [], ROOT / "build" / "specdoc"  # (runner_text has build/spec; they run at once)
    d.mkdir(parents=True, exist_ok=True)
    blocks = re.findall(r"```fut\n(.*?)```", (ROOT / "docs" / "spec.md").read_text(), re.S)
    for i, b in enumerate(blocks):
        f = d / f"block{i + 1}.fut"
        f.write_text(b)
        r = subprocess.run([*runner(exe), "test", str(f)], capture_output=True, text=True, timeout=60)
        if r.returncode:
            bad.append(f"block {i + 1} ({b.splitlines()[0]}): {(r.stdout + r.stderr).strip()}")
    return not bad and len(blocks) > 5, "\n  ".join(bad) or f"only {len(blocks)} blocks"


CHANGED_SRC = """var rate = 2
var unused = 1
class Shape {
  fn area() { return 0 }
  fn name() { return "shape" }
}
class Square : Shape {
  fn init(s) { self.s = s }
}
fn scale(x) { return x * rate }
fn add(a, b) { return a + b }
fn mul(a, b) { return a * b }
test "add" { expect add(1, 2) == 3 }
test "mul" { expect mul(2, 3) == 6 }
test "area" { expect Square(2).area() == 0 }
test "name" { expect Shape().name() == "shape" }
test "scale" { expect scale(3) == 6 }
test "clock" { expect clock() >= 0 }
"""


def runner_changed(exe):
    """`fut test --changed` reruns only what an edit can affect: a function's callers, a base method's callers on a
    subclass that now overrides it, a var's readers; effectful tests always; a save with no code change, nothing.
    Each edit makes the tests it affects fail, so the failures listed are exactly the tests that ran again."""
    if exe.suffix == ".wasm":  # one process runs every test there: nothing to trace, so --changed runs them all
        return True, "native only"
    d = ROOT / "build" / "changed"
    tree(d, {"main.fut": CHANGED_SRC})
    main = d / "main.fut"
    def step(old="", new=""):
        main.write_text(main.read_text().replace(old, new))
        r = subprocess.run([*runner(exe), "test", "--changed", str(main)], capture_output=True, text=True, timeout=60)
        lines = r.stdout.splitlines()
        return (lines[0].split(" (")[0] if lines else "", sorted(l.split()[1] for l in lines if l.startswith("FAIL")))
    got = [step(),                                                        # no cache yet: everything runs
           step(),                                                        # a save with no change: only the clock test
           step("var unused = 1", "var unused = 1  // never read"),       # a comment, and a var nothing reads
           step("return a * b", "return a * b + 1"),                      # one function: only its test
           step("return a * b + 1", "return a * b"),
           step("self.s = s }", "self.s = s }\n  override fn area() { return self.s * self.s }"),  # an override
           step("var rate = 2", "var rate = 5"),                          # a var's initializer: its reader
           step("var rate = 5", "var rate = 2")]
    want = [("6 run, 0 cached, 0 failed", []), ("1 run, 5 cached, 0 failed", []), ("1 run, 5 cached, 0 failed", []),
            ("2 run, 4 cached, 1 failed", ["mul"]), ("2 run, 4 cached, 0 failed", []),
            ("2 run, 4 cached, 1 failed", ["area"]), ("3 run, 3 cached, 2 failed", ["area", "scale"]),
            ("3 run, 3 cached, 1 failed", ["area"])]
    j = subprocess.run([*runner(exe), "test", "--changed", "--json", str(main)], capture_output=True, text=True, timeout=60)
    summary = json.loads(j.stdout.splitlines()[-1]) if j.stdout.strip() else {}
    tests = [json.loads(l)["name"] for l in j.stdout.splitlines()[:-1]]
    ok = got == want and tests == ["area"] and summary.get("run") == 2 and summary.get("cached") == 4 and summary.get("failed") == 1
    return ok, f"got:  {got}\n  want: {want}\n  json: {j.stdout!r}"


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
    exempt = {"not-in-interface": "needs packages: runner_packages checks it", "manifest": "needs a fut.pkg",
              "stale-call": "needs a hot reload", "memory": "needs memory to run out", "js": "needs JavaScript modules",
              "isolate": "needs one isolate to fail while another runs", "replay": "needs fut --replay: runner_replay checks it",
              **{c: "fut perf's finding: runner_perf checks it" for c in ("hot-alloc", "hot-generic", "hot-deopt", "hot-unoptimized")}}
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


def runner_worker(exe):
    """Cloudflare Workers (web/worker.mjs): a serve bundle and libraries boot from a patch, with no sources, and answer
    requests; test bundles (in shards, with run() children, std imports and std/ui's JavaScript module) boot each file
    and child from a patch, with no sources, and pass; all under Node with code generation off as in a Worker. A module the patch installs that the bundle lacks fails loudly.
    With wrangler on PATH, the serve bundle also answers a request in workerd (wrangler dev)."""
    if exe.suffix != ".wasm" or exe.name == "fut-mt.wasm":
        return True, "the single-thread wasm build only"
    d, w = ROOT / "build" / "worker-check", str(ROOT / "web" / "worker.mjs")
    shutil.rmtree(d, ignore_errors=True)
    node = lambda *a: subprocess.run(["node", w, *a], capture_output=True, text=True, timeout=120)
    b = node("build", str(ROOT / "examples" / "worker" / "hello.fut"), str(d / "serve"))
    if b.returncode:
        return False, "build: " + b.stderr
    r1, r2 = node("run", str(d / "serve"), "/"), node("run", str(d / "serve"), "/echo", "--method", "POST", "--body", "hi")
    if r1.stdout != '200 application/json\n{"hello":"from fut","hits":1}\n' or '"method":"POST"' not in r2.stdout or '"body":"hi"' not in r2.stdout:
        return False, f"serve: {r1.stdout!r} {r1.stderr!r}\n  {r2.stdout!r} {r2.stderr!r}"
    specs = [str(ROOT / "tests" / "specs" / f) for f in ("bits.fut", "try.fut", "err_arity.fut", "imports.fut", "isolates.fut", "keep.fut", "syntax2.fut")]
    t = node("build", "--tests", "--shards", "2", "--root", str(ROOT / "tests"), str(d / "tests"), *specs)
    m = json.loads((d / "tests" / "manifest.json").read_text()) if not t.returncode else {}
    r = node("test", str(d / "tests"), "--json")
    last = json.loads(r.stdout.strip().splitlines()[-1]) if r.stdout.strip() else {}
    if t.returncode or len(m.get("shards", [])) != 2 or r.returncode or last.get("failed") or last.get("errors") or last.get("passed", 0) < 44:
        return False, f"tests: {t.stdout}{t.stderr}\n  {r.stdout[-800:]}{r.stderr[-800:]}"
    if [f for f in (d / "tests").rglob("*") if f.suffix in (".fut", ".txt")] or not list((d / "tests").glob("shard-*/p/*.bin")):
        return False, "tests: a shard has sources, or no patches"
    if not list((d / "tests").glob("shard-*/std/ui/dom.js")):  # keep.fut's std/ui externs: its JavaScript module goes in
        return False, "tests: no shard has std/ui's dom.js"
    lib = subprocess.run(["node", "--test", str(ROOT / "tests" / "worker-program.mjs")], capture_output=True, text=True, timeout=120)
    if lib.returncode:  # libraries (--library, --durable): no sources, booted from a patch
        return False, "library: " + (lib.stdout + lib.stderr)[-1500:]
    if [f for f in (d / "serve").rglob("*") if f.suffix in (".fut", ".txt")] or not (d / "serve" / "patch.bin").exists():
        return False, "serve: the bundle has sources, or no patch"
    bj = d / "serve" / "bundle.json"  # a patch whose module isn't in the bundle: a clear 500
    bundle = json.loads(bj.read_text())
    gone = bundle["modules"].pop()
    bj.write_text(json.dumps(bundle))
    bad = node("run", str(d / "serve"), "/")
    if not bad.stdout.startswith("500") or f"module {gone} is not in the bundle" not in bad.stdout:
        return False, f"mismatch: {bad.stdout!r} {bad.stderr!r}"
    if not shutil.which("wrangler"):
        return True, ""
    bundle["modules"].append(gone)
    bj.write_text(json.dumps(bundle))
    import socket
    with socket.socket() as so:
        so.bind(("127.0.0.1", 0))
        port = so.getsockname()[1]
    p = subprocess.Popen(["wrangler", "dev", "--port", str(port)], cwd=d / "serve", stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        import urllib.request
        for _ in range(120):
            try:
                body = urllib.request.urlopen(f"http://127.0.0.1:{port}/", timeout=5).read().decode()
                return body == '{"hello":"from fut","hits":1}', f"wrangler dev: {body!r}"
            except OSError:
                time.sleep(0.5)
        return False, "wrangler dev did not answer"
    finally:
        p.terminate()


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


REPLAY_SRC = """var t0 = clock()
var xs = []
for i in 0..ROLLS { xs.push(floor(random() * 1000)) }
sleep(0.3)
print("rolled {xs} after {floor((clock() - t0) * 10) / 10}s")
try { env(3) } catch e { print(e) }
"""  # env(3) raises: the log says "!", and the replay runs it again to raise the same way


def runner_replay(exe):
    """fut --record log / --replay log: a replay answers clock, random and the rest from the log (and skips sleeps), so
    it prints what the recording did; a changed program raises [replay] where it first differs."""
    if exe.suffix == ".wasm":
        return True, ""  # (a native CLI option; the runtime part is the same code)
    d = Path(tempfile.mkdtemp())
    src, log = d / "r.fut", d / "r.log"
    src.write_text(REPLAY_SRC.replace("ROLLS", "4"))
    rec = subprocess.run([str(exe), "--record", str(log), str(src)], capture_output=True, text=True, timeout=60)
    t = time.time()
    rep = subprocess.run([str(exe), "--replay", str(log), str(src)], capture_output=True, text=True, timeout=60)
    fast = time.time() - t < 0.25
    src.write_text(REPLAY_SRC.replace("ROLLS", "5"))
    bad = subprocess.run([str(exe), "--replay", str(log), str(src)], capture_output=True, text=True, timeout=60)
    ok = (rec.stdout and rep.stdout == rec.stdout and "after 0.3s" in rep.stdout and fast and rec.returncode == rep.returncode == 0
          and "[replay]" in bad.stderr and "operation 6: it calls random(), the recording sleep()" in bad.stderr
          and "\nenv !\n" in log.read_text() and "must be a string" in rep.stdout)
    return ok, f"record: {rec.stdout!r} {rec.stderr!r}\n  replay: {rep.stdout!r} {rep.stderr!r} fast={fast}\n  changed: {bad.stderr!r}"


def runner_init(exe):
    """fut init: a package that runs and passes its tests as made; a name from the directory; nothing overwritten."""
    if exe.suffix == ".wasm":
        return True, "native only"
    d = Path(tempfile.mkdtemp(dir=ROOT / "build"))
    run = lambda *a, cwd=d: subprocess.run([str(exe), *a], capture_output=True, text=True, timeout=60, cwd=cwd)
    try:
        a = run("init", "my-app")
        p = d / "my-app"
        r, t = run("my_app.fut", cwd=p), run("test", "my_app.fut", cwd=p)
        again = run("init", "my-app")
        (d / "old").mkdir()
        (d / "old" / ".gitignore").write_text("node_modules")
        b = run("init", cwd=d / "old")
        ok = (a.returncode == 0 and (p / "fut.pkg").read_text().startswith("name my_app\n") and (p / "my_app.api").exists()
              and r.stdout == "hello, world\n" and t.returncode == 0 and "1 passed" in t.stdout
              and again.returncode == 1 and "already exists" in again.stderr
              and b.returncode == 0 and (d / "old" / ".gitignore").read_text() == "node_modules\n.fut-cache/\n" and (d / "old" / "old.fut").exists())
        return ok, f"init: {a.stdout!r} {a.stderr!r}\n  run: {r.stdout!r} {r.stderr!r}\n  test: {t.stdout!r}\n  again: {again.stderr!r}\n  existing dir: {b.stdout!r} {b.stderr!r}"
    finally:
        shutil.rmtree(d, ignore_errors=True)


def runner_site(exe):
    """web/site.mjs: a page's program as a static site, its first view prerendered. The site's own files (files.json, its JavaScript modules, fut.js
    and fut.wasm) run it, here under Node with std/ui's document of its own; a program that doesn't compile fails the
    build."""
    if exe.suffix != ".wasm" or exe.name == "fut-mt.wasm":
        return True, "the single-thread wasm build only"
    d = ROOT / "build" / "site-check"
    shutil.rmtree(d, ignore_errors=True)
    b = subprocess.run(["node", str(ROOT / "web" / "site.mjs"), "--title", "Tasks <&>", str(ROOT / "examples" / "views.fut"), str(d / "ok")],
                       capture_output=True, text=True, timeout=120)
    if b.returncode:
        return False, "build: " + b.stderr
    files = json.loads((d / "ok" / "files.json").read_text())
    html = (d / "ok" / "index.html").read_text()
    if "/app/views.fut" not in files or "/std/ui/ui.fut" not in files or not (d / "ok" / "std" / "ui" / "dom.js").exists():
        return False, f"files: {sorted(files)}"
    if "<title>Tasks &lt;&amp;&gt;</title>" not in html or '"/app/views.fut"' not in html or "<style data-prerendered>" not in html \
            or '<div id="ui"><div class="column page"><div class="text title">' not in html:
        return False, "index.html: " + html[:400]
    run = """
import { readFileSync } from "node:fs";
import { createFut } from "%s/fut.js";
const at = (p) => new URL("%s/" + p, "file://");
const files = JSON.parse(readFileSync(at("files.json"), "utf8")), enc = new TextEncoder(), err = [];
const fut = await createFut({ wasm: readFileSync(at("fut.wasm")), std: "/std", verbose: false,
  read: (p) => (files[p] == null ? null : enc.encode(files[p])), importModule: (p) => import(at(p.slice(1)).href),
  write: (fd, b) => err.push(Buffer.from(b).toString()) });
const st = await fut.run("/app/views.fut", false);
const dom = await import(at("std/ui/dom.js").href);
console.log(st, dom.html(dom.query("body")).length, err.join(""));
""" % (d / "ok", d / "ok")
    r = subprocess.run(["node", "--input-type=module", "-e", run], capture_output=True, text=True, timeout=120)
    if r.returncode or not r.stdout.startswith("0 ") or int(r.stdout.split()[1]) < 500:
        return False, f"run: {r.stdout!r} {r.stderr[-1500:]!r}"
    (d / "bad.fut").write_text('import "std/ui"\nvar x = \n')
    bad = subprocess.run(["node", str(ROOT / "web" / "site.mjs"), str(d / "bad.fut"), str(d / "bad")], capture_output=True, text=True, timeout=120)
    if bad.returncode != 2 or "did not compile" not in bad.stderr:
        return False, f"a broken program: {bad.returncode} {bad.stderr!r}"
    return True, ""


def runner_fetch_idle(exe):
    """fetch's idleTimeout: a server that accepts and then sends nothing fails in about idleTimeout, long before
    timeout; one that keeps sending (a chunk every 0.3 s for 1.5 s) runs past it; a bad idleTimeout is an error."""
    import socket, threading
    stalled = socket.socket()  # listens and never accepts: the kernel completes the connection, nothing answers
    stalled.bind(("127.0.0.1", 0)), stalled.listen(8)
    trickle = socket.socket()
    trickle.bind(("127.0.0.1", 0)), trickle.listen(8)
    trickle.settimeout(30)

    def serve():
        try:
            c, _ = trickle.accept()
            with c:
                c.recv(65536)
                c.sendall(b"HTTP/1.1 200 OK\r\nContent-Length: 5\r\nConnection: close\r\n\r\n")
                for ch in b"hello":
                    time.sleep(0.3)
                    c.sendall(bytes([ch]))
        except OSError:
            pass
    threading.Thread(target=serve, daemon=True).start()
    d = ROOT / "build" / "fetchidle"
    d.mkdir(parents=True, exist_ok=True)
    (d / "idle.fut").write_text(
        "var t = clock()\n"
        f"var rs = fetchAll([{{url: \"http://127.0.0.1:{stalled.getsockname()[1]}/\", timeout: 30, idleTimeout: 1}},\n"
        f"  {{url: \"http://127.0.0.1:{trickle.getsockname()[1]}/\", timeout: 30, idleTimeout: 0.8}}])\n"
        "var dt = clock() - t\n"
        "print([rs[0].status, rs[0].error, dt >= 0.9, dt < 4])\n"
        "print([rs[1].status, rs[1].body])\n")
    (d / "bad.fut").write_text("fetch({url: \"http://127.0.0.1:9/\", idleTimeout: 0})\n")
    try:
        r = subprocess.run([*runner(exe), str(d / "idle.fut")], capture_output=True, text=True, timeout=60)
        bad = subprocess.run([*runner(exe), str(d / "bad.fut")], capture_output=True, text=True, timeout=60)
    finally:
        stalled.close(), trickle.close()
    want = ['[0, "idle timeout: no data for 1 s (idleTimeout)", true, true]', '[200, "hello"]']
    ok = r.stdout.splitlines() == want and bad.returncode != 0 and "idleTimeout must be a positive number" in bad.stderr
    return ok, f"want: {want}\n  got: {r.stdout.splitlines()}\n  stderr: {r.stderr[-800:]!r}\n  bad: {bad.returncode} {bad.stderr[-300:]!r}"


def runner_background(exe):
    """spawn of a host builtin (docs/isolates.md, background calls): a fast request comes back while a slow one runs;
    waitAny takes the first done, returns nil at 0 or after its limit; cancel ends a request, a sleep and a process at
    once, and join then raises [cancelled]; a failure is a result, as fetch's; a cancelled isolate stops and isn't
    reported; seeded, the calls are made at spawn; bad arguments raise."""
    if exe.suffix == ".wasm":
        return True, ""  # there the host makes each call at spawn (web/fut.js)
    import http.server, socket, threading

    class H(http.server.BaseHTTPRequestHandler):
        def log_message(self, *a): pass

        def do_GET(self):
            if self.path == "/slow":
                time.sleep(1.5)
            body = self.path.encode()
            try:
                self.send_response(200), self.send_header("Content-Length", str(len(body))), self.end_headers()
                self.wfile.write(body)
            except OSError:
                pass
    srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), H)
    srv.daemon_threads = True
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    closed = socket.socket()
    closed.bind(("127.0.0.1", 0))
    port, dead = srv.server_address[1], closed.getsockname()[1]
    closed.close()
    d = ROOT / "build" / "background"
    d.mkdir(parents=True, exist_ok=True)
    (d / "bg.fut").write_text(
        f"var S = \"http://127.0.0.1:{port}\"\n"
        "var t = clock()\n"
        "var slow = spawn fetch({url: S + \"/slow\", timeout: 10})\n"
        "var fast = spawn fetch(S + \"/fast\")\n"
        "var a = waitAny([slow, fast], 5)\n"
        "print([a == fast, fast.join().body, clock() - t < 1])\n"
        "print([waitAny([slow], 0), waitAny([slow], 0.05)])\n"
        "slow.cancel()\n"
        "print([slow.done(), waitAny([slow, fast], nil) == slow])\n"
        "try { slow.join() } catch e { print(e) }\n"
        "var z = spawn sleep(30)\n"
        "var p = spawn exec([\"sleep\", \"30\"])\n"
        "z.cancel()\n"
        "p.cancel()\n"
        "print(clock() - t < 1)\n"
        f"var gone = spawn fetch({{url: \"http://127.0.0.1:{dead}/\", timeout: 5}})\n"
        "var r = gone.join()\n"
        "print([r.status, r.error != nil])\n"
        "var all = spawn execAll([[\"echo\", \"a\"], [\"echo\", \"b\"]])\n"
        "var rs = all.join()\n"
        "print([rs[0].out, rs[1].out])\n"
        "var w = spawn fn() { var c = channel(0) c.recv() }()\n"
        "print(waitAny([w], 0.05))\n"
        "w.cancel()\n"
        "try { w.join() } catch e { print(e) }\n"
        "handle { var h = spawn fetch(\"x\") print(h.join()) } with fetch(q) { return \"handled \" + q }\n")
    (d / "seeded.fut").write_text(
        "var s = spawn sleep(0.01)\n"
        "var e = spawn exec([\"echo\", \"x\"])\n"
        "print([s.done(), e.done(), waitAny([e, s], nil) == e])\n"
        "var w = spawn fn() { var c = channel(0) c.recv() }()\n"
        "print(waitAny([w], 60))\n"
        "w.cancel()\n")
    bads = {"empty": "waitAny([], 1)\n", "neg": "waitAny([spawn sleep(0)], -1)\n", "notask": "waitAny([1], 0)\n",
            "print": "spawn print(1)\n", "arg": "spawn fetch(1)\n"}
    for k, v in bads.items():
        (d / f"bad_{k}.fut").write_text(v)
    try:
        r = subprocess.run([*runner(exe), str(d / "bg.fut")], capture_output=True, text=True, timeout=60)
        sd = subprocess.run([*runner(exe), "--seed", "2", str(d / "seeded.fut")], capture_output=True, text=True, timeout=60)
        bad = {k: subprocess.run([*runner(exe), str(d / f"bad_{k}.fut")], capture_output=True, text=True, timeout=60) for k in bads}
    finally:
        srv.shutdown()
    want = ['[true, "/fast", true]', "[nil, nil]", "[true, true]", "join(): the task was cancelled (t.cancel())", "true",
            "[0, true]", '["a\\n", "b\\n"]', "nil", "join(): the task was cancelled (t.cancel())", "handled x"]
    swant = ["[true, true, true]", "nil"]
    bwant = {"empty": "expects at least one task", "neg": "how many seconds to wait at most", "notask": "a list of tasks, and one is",
             "print": "can't run in the background", "arg": "fetch"}
    bok = all(bad[k].returncode != 0 and w in bad[k].stderr for k, w in bwant.items())
    ok = r.stdout.splitlines() == want and r.returncode == 0 and sd.stdout.splitlines() == swant and sd.returncode == 0 and bok
    return ok, (f"want: {want}\n  got: {r.stdout.splitlines()}\n  stderr: {r.stderr[-800:]!r}\n"
                f"  seeded: {sd.stdout.splitlines()} {sd.stderr[-400:]!r}\n  bad: {[(k, b.returncode, b.stderr[-200:]) for k, b in bad.items()]}")


def runner_fmt(exe):
    """fut fmt: formatting, lexical guard, idempotence on the corpus, stdin, directory and check modes."""
    if exe.suffix == ".wasm":
        return True, ""  # the command is in the native driver

    def run(*args, source=None):
        return subprocess.run([str(exe), "fmt", *args], input=source, capture_output=True, timeout=10)

    cases = [
        (b'  fn  add( x,y ){\n\tvar m={x:x,y:y}// keep  this  \n return m.x+m.y\n }\n',
         b'fn add(x, y) {\n  var m = {x: x, y: y}  // keep  this  \n  return m.x + m.y\n}\n'),
        (b'var xs=[\r\n 1,2,\r\n      3\r\n  ]\r\nvar s="line\r\n{xs.join(", ")} {xs[ 0 ]=}"\r\n',
         b'var xs = [\r\n  1, 2,\r\n  3\r\n]\r\nvar s = "line\r\n{xs.join(", ")} {xs[ 0 ]=}"\r\n'),
        (b'fn f(xs:list< num >):num?{\nreturn xs[- 1: 2][ 0 ]?1:2\n}\n',
         b'fn f(xs: list<num>): num? {\n  return xs[-1:2][0] ? 1 : 2\n}\n'),
        (b'import "std/ui"\nview V{\nbutton .some-name.col-md-1 id:"v" on click {n+=1}\ntext 1+n\n}\n',
         b'import "std/ui"\nview V {\n  button .some-name.col-md-1 id: "v" on click { n += 1 }\n  text 1+n\n}\n'),
        (b'fn f(){\nreturn\n( 1 )\n}\n\n\nvar xs=[1,2]\n',
         b'fn f() {\n  return\n  (1)\n}\n\nvar xs = [1, 2]\n'),
    ]
    for src, want in cases:
        r = run("--stdin", source=src)
        if r.returncode or r.stdout != want:
            return False, f"source {src!r}\n  want {want!r}\n  got {r.stdout!r} {r.stderr!r}"
        again = run("--stdin", source=r.stdout)
        if again.returncode or again.stdout != r.stdout:
            return False, f"second pass for {src!r}: {again.stdout!r} {again.stderr!r}"

    lexical_errors = {
        ROOT / "tests" / "err_char.fut": b"line 1: this character can be in a string or a comment, not in code",
        ROOT / "tests" / "err_recovery_members.fut": b"line 9: use '==' for equality",
    }
    tracked = subprocess.run(["git", "ls-files", "-z", "*.fut"], cwd=ROOT, capture_output=True, check=True).stdout
    for name in sorted(n for n in tracked.decode().split("\0") if n):  # the repo's files (not an editor's clone of it)
        f = ROOT / name
        src = f.read_bytes()
        a = run("--stdin", source=src)  # each pass verifies the compiler's tokens, comments and line boundaries
        if f in lexical_errors:
            if a.returncode != 2 or a.stdout or lexical_errors[f] not in a.stderr:
                return False, f"{f}: expected a lexical error, got {a.stdout!r} {a.stderr!r}"
            continue
        if a.returncode:
            return False, f"{f}: {a.stderr!r}"
        b = run("--stdin", source=a.stdout)
        if b.returncode or a.stdout != b.stdout:
            return False, f"{f}: second pass differs {b.stderr!r}"

    with tempfile.TemporaryDirectory() as tmp:
        d = Path(tmp)
        (d / "nested").mkdir()
        f, other = d / "nested" / "x.fut", d / "x.txt"
        src, want = cases[0]
        f.write_bytes(src)
        f.chmod(0o640)
        other.write_bytes(src)
        check = run("--check", tmp, str(f))
        if check.returncode != 1 or check.stdout != os.fsencode(f) + b"\n" or f.read_bytes() != src:
            return False, f"--check: {check.returncode}, {check.stdout!r} {check.stderr!r}"
        rewrite = run(tmp)
        if rewrite.returncode or f.read_bytes() != want or f.stat().st_mode & 0o777 != 0o640 or other.read_bytes() != src:
            return False, f"directory rewrite: {rewrite.returncode}, {rewrite.stderr!r}"
        clean = run("--check", tmp)
        if clean.returncode or clean.stdout:
            return False, f"clean --check: {clean.returncode}, {clean.stdout!r} {clean.stderr!r}"
        for bad, message in [(b'var x = "unclosed', b"unterminated string"),
                             (b'var x = 1 . 2\n', b"would change the token stream")]:
            f.write_bytes(bad)
            reject = run(str(f))
            if reject.returncode != 2 or message not in reject.stderr or f.read_bytes() != bad:
                return False, f"expected refusal for {bad!r}: {reject.returncode}, {reject.stderr!r}"
    return True, ""


def runner_refs(exe):
    with tempfile.TemporaryDirectory() as d:
        src = Path(d) / "refs.fut"
        src.write_text('class Game { var pointer: Pointer }\nclass Pointer { var hover }\n'
                       'class Other { var hover }\nfn use(g: Game, o: Other, dynamic) {\n'
                       '  var p = g.pointer\n  p.hover = g.pointer.hover\n  o.hover = 1\n  dynamic.hover = 2\n}\n'
                       'throw "top level ran"\n')
        def run(*args):
            return subprocess.run([str(exe), *args], text=True, capture_output=True)
        check = run("check", src)
        writes = run("refs", src, "Pointer.hover", "--writes")
        missing = run("refs", src, "Game.missing")
        src.write_text(src.read_text().replace("g.pointer.hover", "g.pointer.hovre"))
        bad = run("check", src)
        ok = (check.returncode == 0 and not check.stdout and not check.stderr and writes.returncode == 0
              and writes.stdout.splitlines() == [f"{src.resolve()}:6:5: write Pointer.hover",
                                                  f"{src.resolve()}:8:11: possible write Pointer.hover"]
              and missing.returncode == 2 and bad.returncode == 1 and "[no-field]" in bad.stderr)
        return ok, f"{check!r}\n{writes!r}\n{missing!r}\n{bad!r}"


def runner_bundle(exe):
    """fut bundle: a macOS app that runs its program from a patch, without the sources, on the libraries in it (each
    extern's, and its companions), after the originals are gone. A patch from other sources is refused."""
    if exe.suffix == ".wasm":
        return True, "native only"
    with tempfile.TemporaryDirectory() as d:
        d = Path(d)
        (d / "lib").mkdir()
        (d / "twice.c").write_text("double twice(double x) { return 2 * x; }\ndouble thrice(double x) { return 3 * x; }\n")
        (d / "tw").mkdir()  # a package's externs (extern tw fn: their names are qualified, tw/tw.twice)
        (d / "fut.pkg").write_text("name app\nversion 0.1.0\ndep tw tw\n")
        (d / "tw" / "fut.pkg").write_text("name tw\nversion 0.1.0\nc tw ../lib/libtwice.dylib\n")
        (d / "extra.c").write_text("int extra(void) { return 1; }\n")
        for c, lib in (("twice.c", "libtwice.dylib"), ("extra.c", "libtwice_extra.dylib")):
            subprocess.run(["clang", "-shared", "-o", str(d / "lib" / lib), str(d / c)], check=True)
        src = d / "app.fut"
        (d / "tw" / "tw.fut").write_text("extern tw fn twice(num): num\npub fn doubled(n) { return twice(n) }\n")
        src.write_text(f'import "tw" as tw\nextern "{d / "lib" / "libtwice.dylib"}" fn thrice(num): num\nextern fn strlen(str): long\n'
                       'class Box { fn init(v) { self.v = v } fn get() { return self.v } }\n'
                       'import "std/lists"\nvar boxes = lists.map([1, 2, 3], fn(n) { return Box(tw.doubled(n)) })\n'
                       'fn main() { print(lists.map(boxes, fn(b) { return b.get() }), strlen("four"), thrice(2)) }\n')
        b = subprocess.run([str(exe), "bundle", "-o", str(d / "App.app"), str(src)], text=True, capture_output=True)
        shutil.rmtree(d / "lib")
        src.unlink()
        r = subprocess.run([str(d / "App.app" / "Contents" / "MacOS" / "app")], text=True, capture_output=True)
        has = sorted(p.name for p in (d / "App.app" / "Contents" / "MacOS").iterdir())
        patch = d / "App.app" / "Contents" / "Resources" / "app.patch"
        patch.write_bytes(patch.read_bytes().replace(b"FUTN2 ", b"FUTN2 0", 1))
        other = subprocess.run([str(d / "App.app" / "Contents" / "MacOS" / "app")], text=True, capture_output=True)
        ok = (b.returncode == 0 and r.returncode == 0 and r.stdout == "[2, 4, 6] 4 6\n" and has == ["app", "libtwice.dylib", "libtwice_extra.dylib"]
              and other.returncode == 1 and "other sources" in other.stderr)
        return ok, f"{b!r}\n{r!r}\n{has}\n{other!r}"


def runner_stress(exe):
    """FUT_DEOPT_STRESS: tests/opt_*.fut, every function optimized after two calls, give the same output with one check
    in three failing at random as well (Passes::stressGuards), which takes every resume point they have."""
    if exe.suffix == ".wasm":
        return True, "native only"
    bad = []
    for t in sorted((ROOT / "tests").glob("opt_*.fut")):
        if t.with_suffix(".stderr").exists():
            continue
        want = re.findall(r"// expect: ?(.*)", t.read_text())
        for seed in (1, 2):
            r = subprocess.run([str(exe), str(t)], capture_output=True, text=True, timeout=120,
                               env=dict(os.environ, FUT_DEOPT_STRESS=f"3,{seed}", FUT_HOT="2"))
            if r.stdout.splitlines() != want or r.returncode != 0:
                bad.append(f"{t.name} (seed {seed}): want {want}\n  got {r.stdout.splitlines()}\n  {r.stderr.strip()}")
    return not bad, "\n  ".join(bad)


def runner_publish(exe):
    """fut --publish: a chain of patches, which fut-run follows as the program runs. A new function, a reload() that
    moves the data, a compile error (skipped), a reload() that fails (its data back, its code kept), the publisher
    restarting (the client starts again, on the new chain), then the program's end."""
    if exe.suffix == ".wasm":
        return True, "native only"
    runner = exe.with_name(exe.name.replace("fut", "fut-run", 1))
    with tempfile.TemporaryDirectory() as d:
        d = Path(d)
        src, chain, out, err = d / "app.fut", d / "chain", d / "out", d / "err"
        src.write_text('var count = 0\nfn step() { return 1 }\nfn label() { return "a" }\n'
                       'fn main() {\n  var last = ""\n  while label() != "end" {\n'
                       '    if label() != last { last = label() print(last, count) }\n    count += step()\n    sleep(0.005)\n  }\n}\n')
        log = []
        def wait(f, text, timeout=30):
            end = time.time() + timeout
            while time.time() < end:
                if f.exists() and text in f.read_text(errors="replace"):
                    return True
                time.sleep(0.02)
            log.append(f"no {text!r} in {f.name}: {f.read_text() if f.exists() else '(none)'}")
            return False
        def edit(*pairs):  # (old, new), ...: in one write, so the publisher can't compile between them (one patch)
            time.sleep(0.05)  # (a change within the publisher's mtime check)
            text = src.read_text()
            for old, new in zip(pairs[::2], pairs[1::2]):
                text = text.replace(old, new)
            src.write_text(text)
        pub = subprocess.Popen([str(exe), "--publish", str(chain), str(src)], stderr=open(d / "pub", "w"))
        client = None
        try:
            ok = wait(chain / "0.patch", "")
            client = subprocess.Popen([str(runner), str(chain)], stdout=open(out, "w"), stderr=open(err, "w"))
            ok = ok and wait(out, "a 0")
            edit('return "a"', 'return "b"')
            ok = ok and wait(out, "\nb ")
            edit('fn step()', 'var extra = 1000000\nfn reload() { count += extra }\nfn step()', 'return "b"', 'return "c"')
            ok = ok and wait(out, "\nc 1")
            edit('fn step()', 'fn broken( {\nfn step()')
            ok = ok and wait(d / "pub", "a failed compile's state")
            edit('fn broken( {\n', '', 'count += extra', 'count += 5000000 throw "no"', 'return "c"', 'return "d"')
            ok = ok and wait(err, "reload failed: its data is as it was") and wait(out, "\nd 1")
            pub.terminate(), pub.wait()
            edit('return "d"', 'return "z"')
            pub = subprocess.Popen([str(exe), "--publish", str(chain), str(src)], stderr=open(d / "pub", "w"))
            ok = ok and wait(err, "a new chain: starting again") and wait(out, "z 0")
            edit('return "z"', 'return "end"')
            ok = ok and client.wait(timeout=30) == 0
            lines = out.read_text().split()
            d1 = int(lines[lines.index("d") + 1]) if "d" in lines else -1
            ok = ok and 1000000 <= d1 < 5000000  # (the failed reload's data went back)
        finally:
            pub.kill()
            if client and client.poll() is None:
                client.kill()
        return ok, "\n".join(log) + f"\nout: {out.read_text() if out.exists() else ''}\nerr: {err.read_text() if err.exists() else ''}"


def runner_reloc(exe):
    """Reloads compiled by a server (tools/wasm-reloc): a client that has no sources applies the server's patches and
    ends up as a client that compiled them, in state and output; and the server's code and state are the compiling
    client's, whatever its program did meanwhile."""
    if exe.name != "fut.wasm":
        return True, "fut.wasm only"
    cases = sorted((ROOT / "tools" / "wasm-reloc" / "cases").glob("step*.fut"))
    # and a last step with more new bodies than a 4096-byte block of cells holds, made after the client has run
    big = ROOT / "build" / "reloc-many.fut"
    big.write_text(cases[-1].read_text() + "".join(f"fn many{i}(x) {{ return x * {i} }}\n" for i in range(4300)))
    tool = str(ROOT / "tools" / "wasm-reloc" / "reloc.mjs")
    r = subprocess.run(["node", tool, *map(str, cases), str(big)], capture_output=True, text=True, timeout=300)
    if r.returncode:
        return False, (r.stdout + r.stderr).strip()
    for ex in ("hello-ui", "views"):  # real programs (std's ui, its DOM externs): load, add a function, take it out
        src = (ROOT / "examples" / f"{ex}.fut").read_text()
        edited = ROOT / "build" / f"reloc-{ex}.fut"
        edited.write_text(src + "\nfn relocExtra(x) { return x * 7 }\nvar relocV = print(\"extra {relocExtra(6)}\")\n")
        r = subprocess.run(["node", tool, str(ROOT / "examples" / f"{ex}.fut"), str(edited), str(ROOT / "examples" / f"{ex}.fut")], capture_output=True, text=True, timeout=300)
        if r.returncode:
            return False, f"{ex}: " + (r.stdout + r.stderr).strip()
    # what a run alone does, a server doesn't: a first run that fails isn't undone, and a missing method's call (caught)
    # interns no symbol, so the next compile numbers its names as the client's runtime does (src/rt.cpp, rtInit)
    runs = [ROOT / "build" / f"reloc-run{i}.fut" for i in range(3)]
    runs[0].write_text('var z = nil\nprint("first")\nz.foo()\n')
    runs[1].write_text('var z = nil\ntry { z.foo() } catch e { print("caught") }\n')
    runs[2].write_text(runs[1].read_text() + 'fn brandNew(q) { return q + 1 }\nprint(brandNew(41))\n')
    r = subprocess.run(["node", tool, "--loose", *map(str, runs)], capture_output=True, text=True, timeout=300)
    if r.returncode:
        return False, "runs: " + (r.stdout + r.stderr).strip()
    # the live relay streaming patches: a publisher's chain, a page following it, one that joins late, a new chain
    r = subprocess.run(["node", str(ROOT / "tools" / "wasm-reloc" / "relay-check.mjs")], capture_output=True, text=True, timeout=300)
    if r.returncode:
        return False, "relay: " + (r.stdout + r.stderr).strip()
    # web/site.mjs --patches: a site without sources shows what the one with them shows
    r = subprocess.run(["node", str(ROOT / "tools" / "wasm-reloc" / "site-check.mjs"), str(ROOT / "examples" / "hello-ui.fut")], capture_output=True, text=True, timeout=300)
    if r.returncode:
        return False, "site --patches: " + (r.stdout + r.stderr).strip()
    # web/patch-serve.mjs: a client with no sources, its edits, a rollback and a compile error, over HTTP
    r = subprocess.run(["node", str(ROOT / "tools" / "wasm-reloc" / "serve-test.mjs")], capture_output=True, text=True, timeout=120)
    return r.returncode == 0, "patch-serve: " + (r.stdout + r.stderr).strip()


PROFILE_SRC = """class P {
  var x = 0
  fn bump() { self.x += 1; return [self.x] }
}
fn sq(x) { return x * x }
fn sum(n) {
  var s = 0
  for i in 0..n { s += sq(i) }
  return s
}
fn deep(n) {
  if n == 0 { throw "x" }
  return deep(n - 1)
}
fn catcher() {
  var got = []
  for i in 0..4 {
    try { deep(3) } catch e { got.push([i]) }
  }
  return got
}
fn apply(xs, f) {
  var out = 0
  for x in xs { out += f(x) }
  return out
}
fn score(j) {
  var s = 0
  for i in 0..100 { s += i % (j + 1) }
  return [s]
}
fn crunch(jobs, results) ! chan {
  for job in jobs { results.send(score(job)[0]) }
}
fn main() {
  var jobs = channel(8)
  var results = channel(8)
  var ws = []
  for i in 0..3 { ws.push(spawn crunch(jobs, results)) }
  for j in 0..12 { jobs.send(j) }
  jobs.close()
  var total = 0
  for i in 0..12 { total += results.recv() }
  for w in ws { w.join() }
  print(total)
}
var p = P()
for i in 0..5 { p.bump() }
print(sum(10), len(catcher()), apply([1, 2, 3], fn(x) { return x + 1 }))
"""
PROFILE_WANT = {  # name: (calls, iters, allocs), the same natively and in wasm, with one isolate or several
    "P.bump": (5, 0, 5), "sq": (10, 0, 0), "sum": (1, 10, 0), "deep": (16, 0, 0), "catcher": (1, 4, 5), "apply": (1, 3, 0),
    "score": (12, 1200, 12), "crunch": (3, 12, 0), "main": (1, 30, 10), "fn@49": (3, 0, 0)}


def runner_profile(exe):
    """fut --profile out: exact counts per function (calls, loop iterations, self allocations), keyed as fut map keys
    declarations: the same numbers on every platform, through a catch that unwinds frames, lambdas and isolates."""
    if getattr(exe, "split", False):
        return True, ""  # (the compiling instance's counters aren't the program's: --profile runs unsplit)
    d = ROOT / "build" / "profile" / ("profile" + exe.suffix)
    tree(d, {"p.fut": PROFILE_SRC})
    out = d / "p.prof"
    r = subprocess.run([*runner(exe), "--profile", str(out), str(d / "p.fut")], capture_output=True, text=True, timeout=120)
    recs = [json.loads(l) for l in out.read_text().splitlines()] if out.exists() else []
    got = {x["name"]: (x["calls"], x["iters"], x["allocs"]) for x in recs if x.get("type") == "fn"}
    m = subprocess.run([*runner(exe), "map", "--json", str(d / "p.fut")], capture_output=True, text=True, timeout=60)
    hashes = {x["name"]: x["hash"] for x in (json.loads(l) for l in m.stdout.splitlines() if l.startswith("{")) if x.get("type") in ("fn", "method")}
    named = {x["name"].split(".")[-1]: x["hash"] for x in recs if x.get("type") == "fn" and "@" not in x["name"]}
    deep = {x["name"]: x["deep"] for x in (json.loads(l) for l in m.stdout.splitlines() if l.startswith("{")) if "deep" in x}
    pdeep = {x["name"].split(".")[-1]: x.get("deep") for x in recs if x.get("type") == "fn" and "@" not in x["name"]}
    opened = {x["name"] for x in recs if x.get("deepOpen")}
    ok = (r.returncode == 0 and r.stdout == "285 4 9\n3257\n" and got == PROFILE_WANT and recs[0].get("type") == "profile"
          and named == {k: hashes.get(k) for k in named} and pdeep == {k: deep.get(k) for k in pdeep} and opened == {"apply"})
    return ok, f"got: {got!r}\n  hashes: {named!r} vs map {hashes!r}\n  deep: {pdeep!r} vs map {deep!r}, open {opened!r}\n  out: {r.stdout!r} {r.stderr!r}"


FRAMES_SRC = """fn particle(i) { return [i] }
fn update(n) {
  var out = []
  for i in 0..n { out.push(particle(i)) }
  return out
}
for f in 0..6 {
  update(f == 3 ? 1000 : 10)
  frameMark()
}
"""


def runner_profile_frames(exe):
    """fut --profile: frames (present() or frameMark() ends one): each frame's steps and allocations, exact, and how
    many calls and iterations each function made per frame, as log2 histograms."""
    d = ROOT / "build" / "profile" / ("profile_frames" + exe.suffix)
    tree(d, {"f.fut": FRAMES_SRC})
    out = d / "f.prof"
    r = subprocess.run([*runner(exe), "--profile", str(out), str(d / "f.fut")], capture_output=True, text=True, timeout=120)
    recs = [json.loads(l) for l in out.read_text().splitlines()] if out.exists() else []
    frames = [(x["steps"], x["allocs"]) for x in recs if x.get("type") == "frame"]
    summary = next((x for x in recs if x.get("type") == "frames"), {})
    fns = {x["name"]: x for x in recs if x.get("type") == "fn"}
    ok = (r.returncode == 0 and frames == [(21, 11)] * 3 + [(2001, 1001)] + [(21, 11)] * 2 and summary.get("n") == 6
          and fns.get("particle", {}).get("callsPerFrame") == {"8": 5, "512": 1} and fns.get("update", {}).get("itersPerFrame") == {"8": 5, "512": 1}
          and "itersPerFrame" not in fns.get("particle", {}))
    return ok, f"{r.stderr}\n  {out.read_text() if out.exists() else ''}"


SITES_SRC = """class P { var x = 0 }
fn keep(n) {
  var out = []
  for i in 0..n { out.push(P()) }
  return out
}
fn churn(n) {
  var s = 0
  for i in 0..n {
    var t = [i, i + 1]
    s += t[0]
  }
  return s
}
fn both(n) {
  var a = keep(n)
  var f = fn(x) { return x + n }
  return [a, f]
}
var kept = keep(100000)
print(churn(400000))
var b = both(3)
"""


def runner_profile_sites(exe):
    """fut --profile: allocation sites, by function, line and kind (an instance's class), JIT code's inline
    allocations too, and how many of each a collection found still reachable."""
    d = ROOT / "build" / "profile" / ("profile_sites" + exe.suffix)
    tree(d, {"s.fut": SITES_SRC})
    out = d / "s.prof"
    r = subprocess.run([*runner(exe), "--profile", str(out), str(d / "s.fut")], capture_output=True, text=True, timeout=120)
    recs = [json.loads(l) for l in out.read_text().splitlines()] if out.exists() else []
    sites = {(x["name"], x["line"], x["kind"]): x for x in recs if x.get("type") == "allocsite"}
    count = {k: v["count"] for k, v in sites.items()}
    want = {("keep", 4, "P"): 100003, ("keep", 3, "list"): 2, ("churn", 10, "list"): 400000, ("both", 17, "closure"): 1, ("both", 18, "list"): 1}
    kept = sites.get(("keep", 4, "P"), {})
    churned = sites.get(("churn", 10, "list"), {})
    ok = (r.returncode == 0 and {k: count.get(k) for k in want} == want and recs.index(churned) < recs.index(kept)
          and kept.get("survived", 0) + kept.get("young", 0) >= 100000 and churned.get("survived", 0) < 1000
          and sum(x["count"] for x in sites.values()) == next(x["allocs"] for x in recs if x.get("type") == "profile"))
    return ok, f"{r.stderr}\n  {sorted(count.items())!r}\n  {churned!r} {kept!r}"


OSR_MANY_SRC = """fn three(n) {
  var a = 0
  for i in 0..n { a = (a + i * 3) % 1000003 }
  var b = 0
  for i in 0..n { b = (b + i * 7 + a) % 1000003 }
  var c = 0
  var j = 0
  while j < n { c = (c + j * 11 + b) % 1000003  j += 1 }
  return [a, b, c]
}
print(three(3000000))
"""


def runner_osr_once(exe):
    """OSR: one compile has ways into a function's several outermost loops. In wasm, OSR code carries on in itself
    at each loop it reaches (gen_ir.h REENTER), which took a compile per loop; natively, a frame that comes to a loop
    another frame's compile has a way into takes it (tests/osr.fut phases)."""
    if exe.suffix == ".wasm" and (getattr(exe, "split", False) or getattr(exe, "interp", False)):
        return True, ""
    d = ROOT / "build" / "osr" / ("once" + exe.suffix)
    tree(d, {"o.fut": OSR_MANY_SRC, "p.fut": (ROOT / "tests" / "osr.fut").read_text()})
    r = subprocess.run([*runner(exe), "-v", str(d / ("o.fut" if exe.suffix == ".wasm" else "p.fut"))], capture_output=True, text=True, timeout=300)
    osr = [l for l in r.stderr.splitlines() if "OSR into " + ("three" if exe.suffix == ".wasm" else "phases") in l]
    if exe.suffix == ".wasm":
        ok = r.stdout == "[135, 999103, 8595]\n" and osr == ["[fut] opt: OSR into three, loop 0", "[fut] opt: OSR into three, loop 1 (with another's)",
                                                            "[fut] opt: OSR into three, loop 2 (with another's)"]
    else:  # (the sampler moves frames: whether the inner call gets there first can vary, but never a second compile)
        ok = r.returncode == 0 and "991552" in r.stdout and all("(with another's)" in l for l in osr if "loop 1" in l)
    return ok, f"{r.stdout}\n  {osr!r}\n  {r.stderr[-2000:]}"


PERF_SRC = """class P { var x = 0  var y = 0 }
class Q { var v = 0 }
fn gone(n) {  // the optimizing tier makes no P
  var s = 0
  for i in 0..n { var p = P()  p.x = i  s += p.x }
  return s
}
fn kept(n) {  // each Q escapes into the list
  var out = []
  for i in 0..n { out.push(Q()) }
  return len(out)
}
fn mixed(xs) {  // strings and numbers through one +
  var s = 0
  for x in xs { s = s + x }
  return s
}
class A { var v = 1 }
fn get(o) { return o.v * 2 }
fn go(o, n) { var s = 0  for i in 0..n { s = get(o) } return s }
fn big(n) {
  var xs = [1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 37, 38, 39, 40, 41, 42, 43, 44, 45, 46, 47, 48, 49, 50, 51, 52, 53, 54, 55, 56, 57, 58, 59, 60, 61, 62, 63, 64, 65, 66, 67, 68, 69, 70]
  var t = 0
  for i in 0..n { t += xs[i % 70] }
  return t
}
var t = 0
for k in 0..3000 { t += gone(100) + kept(100) + big(100) }
var xs = []
for i in 0..1000 { xs.push(i % 2 == 0 ? i : "a") }
var m = ""
for k in 0..3000 { m = str(mixed(xs)) }
var a = A()
for k in 0..2000 { go(a, 10) }
a.v = vec2f(1, 2)
for k in 0..2000 { go(a, 10) }
print(t)
fn wrapped(n) {  // a list literal, made each time
  var out = []
  for i in 0..n { out.push([i]) }
  return len(out)
}
for k in 0..3000 { t += wrapped(100) }
"""


def runner_perf(exe):
    """fut perf: what hot code does that it shouldn't, each with its code: allocations the optimizing tier doesn't
    remove (and not those it does), arithmetic on values not always numbers, checks that kept failing, a function it
    can't optimize; --json, --check, and nothing to say about a program that does none of it."""
    if exe.suffix == ".wasm":
        return True, ""  # (child runs: the native binary's)
    d = ROOT / "build" / "perf"
    tree(d, {"p.fut": PERF_SRC, "clean.fut": "fn sq(x) { return x * x }\nfn sum(n) { var s = 0  for i in 0..n { s += sq(i) } return s }\nvar s = 0\nfor k in 0..2000 { s += sum(100) }\nprint(s)\n"})
    r = subprocess.run([str(exe), "perf", "--json", str(d / "p.fut")], capture_output=True, text=True, timeout=300)
    got = [json.loads(l) for l in r.stdout.splitlines() if l.startswith("{")]
    found = {(x["code"], x["line"]) for x in got if x.get("type") == "finding"}
    want = {("hot-alloc", 10), ("hot-alloc", 40), ("hot-alloc", 15), ("hot-generic", 15), ("hot-deopt", 19), ("hot-unoptimized", 21)}
    t = subprocess.run([str(exe), "perf", "--check", str(d / "p.fut")], capture_output=True, text=True, timeout=300)
    c = subprocess.run([str(exe), "perf", "--check", str(d / "clean.fut")], capture_output=True, text=True, timeout=300)
    e = subprocess.run([str(exe), "explain", "hot-alloc"], capture_output=True, text=True, timeout=60)
    fs = {x["key"]: x for x in got if x.get("type") == "finding"}
    q = next((x for x in fs.values() if x["code"] == "hot-alloc" and x["line"] == 10), {})
    g = next((x for x in fs.values() if x["code"] == "hot-generic"), {})
    shaped = ("escapes" in q.get("message", "") and q.get("fn") == "kept" and q.get("col") == 3 and q.get("rule", "").startswith("Warning")
              and q.get("fix") and "both operands" in g.get("message", "") and "steps" in q)
    # a baseline: the same program again, nothing new and nothing fixed; --check passes with nothing new
    (d / "base.json").write_text(r.stdout)
    prof = d / "run.prof"
    b = subprocess.run([str(exe), "perf", "--json", "--check", "--baseline", str(d / "base.json"), "--save", str(prof), str(d / "p.fut")], capture_output=True, text=True, timeout=300)
    bl = [json.loads(l) for l in b.stdout.splitlines() if l.startswith("{")]
    summary = next((x for x in bl if x.get("type") == "perf"), {})
    based = (b.returncode == 0 and summary.get("new") == 0 and summary.get("fixed") == 0 and all(x.get("status") == "still" for x in bl if x.get("type") == "finding"))
    # the report from the saved profile: the same findings, without running the program
    p2 = subprocess.run([str(exe), "perf", "--json", str(prof)], capture_output=True, text=True, timeout=60)
    again = {x["key"] for x in map(json.loads, (l for l in p2.stdout.splitlines() if l.startswith("{"))) if x.get("type") == "finding"}
    ok = (r.returncode == 0 and want <= found and ("hot-alloc", 5) not in found and t.returncode == 1 and "[hot-alloc]" in t.stdout and ":10:3: warning: " in t.stdout
          and c.returncode == 0 and "nothing found in hot code" in c.stdout and e.stdout.startswith("hot-alloc: Warning") and shaped and based and again == set(fs))
    return ok, f"{sorted(found)} shaped {shaped} based {based} again {again == set(fs)}\n  {r.stderr[-1000:]}\n  check: {t.returncode} {t.stdout}\n  clean: {c.returncode} {c.stdout} {c.stderr[-500:]}\n  baseline: {b.returncode} {b.stdout[-800:]} {b.stderr[-300:]}"


def runner_allocs_made(exe):
    """expect allocs: a failure names what the block made, by kind (an instance by its class)."""
    d = ROOT / "build" / "profile" / ("allocs_made" + exe.suffix)
    tree(d, {"a_test.fut": "class P { var x = 0 }\ntest \"a\" {\n  expect allocs { var a = [P(), P()] } == 0\n}\n"})
    r = subprocess.run([*runner(exe), "test", str(d / "a_test.fut")], capture_output=True, text=True, timeout=120)
    return r.returncode != 0 and "made 2 P, 1 list" in r.stdout + r.stderr, r.stdout + r.stderr


TIME_SRC = """fn small(x) { return x * 2 + 1 }
fn other(x) { return x + 1 }
fn work(n) {
  var s = 0
  for i in 0..n { s = s + small(i) % 7 + other(i) }
  return s
}
var t = 0
for k in 0..300 { t = t + work(1000) }
print(t)
"""


def runner_profile_time(exe):
    """fut --profile out --time small,work: exactly those functions timed, each call (small stays timed however hot it
    gets: it never tiers up or inlines), its time with and without its timed callees, and a histogram of call times."""
    d = ROOT / "build" / "profile" / ("profile_time" + exe.suffix)
    tree(d, {"t.fut": TIME_SRC})
    out = d / "t.prof"
    r = subprocess.run([*runner(exe), "--profile", str(out), "--time", "small,work", str(d / "t.fut")], capture_output=True, text=True, timeout=120)
    recs = [json.loads(l) for l in out.read_text().splitlines()] if out.exists() else []
    fns = {x["name"]: x for x in recs if x.get("type") == "fn"}
    small, work = fns.get("small", {}), fns.get("work", {})
    ok = (r.returncode == 0 and recs and recs[0].get("pass") == "time" and set(fns) == {"small", "work"}
          and small.get("calls") == 300000 and work.get("calls") == 300 and work.get("iters") == 300000
          and sum(small.get("callUs", {}).values()) == 300000 and sum(work.get("callUs", {}).values()) == 300
          and 0 < work.get("selfMs", 0) < work.get("ms", 0) and small.get("selfMs") == small.get("ms"))
    return ok, f"{r.stdout}{r.stderr}\n  {out.read_text() if out.exists() else ''}"


COUNTERS_SRC = """type Io = {xs: storage<list<num>>, out: storage<list<num>>}
gpu var T: list<num> = [1, 2, 3, 4, 5, 6, 7, 8]
gpu compute(64) fn odd(c: ComputeIn, io: Io) {
  var x = io.xs[c.x]
  if c.x % 4 == 0 { x = x * 3 + T[c.x % 8] }
  io.out[c.x] = x
}
var io = {xs: f32s(4096), out: f32s(4096)}
for f in 0..3 {
  profileCount("hits", f * 10)
  profileCount("hits", 1)
  if f == 1 { gpuDispatch(odd, {workgroups: 64, groups: {Io: io}}) }
  frameMark()
}
print(io.out[4])
"""


def runner_profile_counters(exe):
    """fut --profile: profileCount's counters, each frame's and in all; a gpu fn run on the CPU's invocations, the
    nodes its gangs evaluated a lane at a time, its gathers and how full its gangs' lanes were."""
    d = ROOT / "build" / "profile" / ("profile_counters" + exe.suffix)
    tree(d, {"c.fut": COUNTERS_SRC})
    out = d / "c.prof"
    r = subprocess.run([*runner(exe), "--profile", str(out), str(d / "c.fut")], capture_output=True, text=True, timeout=120)
    recs = [json.loads(l) for l in out.read_text().splitlines()] if out.exists() else []
    frames = [{k: v for k, v in x.get("counters", {}).items() if k == "hits"} for x in recs if x.get("type") == "frame"]  # (and fut's own: compiles)
    summary = next((x for x in recs if x.get("type") == "frames"), {})
    gpu = next((x for x in recs if x.get("type") == "gpu"), {})
    ok = (r.returncode == 0 and r.stdout.strip() == "5" and recs and recs[0].get("counters", {}).get("hits") == 33
          and frames == [{"hits": 1}, {"hits": 11}, {"hits": 21}] and summary.get("counters", {}).get("hits") == {"p50": 11, "p95": 21, "max": 21}
          and gpu.get("name") == "odd" and gpu.get("invocations") == 4096 and gpu.get("byLane") == 1024 and gpu.get("gathers") == 64
          and gpu.get("alone") == 0 and 0.7 < gpu.get("laneFill", 0) < 0.8 and gpu.get("hash"))
    return ok, f"{r.stdout}{r.stderr}\n  {out.read_text() if out.exists() else ''}"


GPU_COUNTERS_SRC = """import "std/gpu"
var g = gpu.open({headless: true, width: 8, height: 8, place: "gpu"})  // (its GPU traffic: no map moved to the CPU)
gpu fn twice(x: num, k: num): num { return x * k }
var xs = f32s(1000)
for f in 0..3 {
  g.map(twice, xs, [2])
  frameMark()
}
"""


def runner_profile_gpu(exe):
    """fut --profile with std/gpu: each frame's uploads, readbacks (and the wait for them), dispatches and submits."""
    if exe.suffix == ".wasm" or not (ROOT / "build" / "libfutgpu.dylib").exists():
        return True, ""  # (natively, with the GPU library: python3 build.py gpu)
    d = ROOT / "build" / "profile" / ("profile_gpu" + exe.suffix)
    tree(d, {"g.fut": GPU_COUNTERS_SRC})
    out = d / "g.prof"
    r = subprocess.run([str(exe), "--profile", str(out), "--pass", "wall", str(d / "g.fut")], capture_output=True, text=True, timeout=120)
    recs = [json.loads(l) for l in out.read_text().splitlines()] if out.exists() else []
    frames = [{k: v for k, v in x.get("counters", {}).items() if k.startswith("gpu.") and not k.endswith("Us") and k != "gpu.passes"} for x in recs if x.get("type") == "frame"]
    want = {"gpu.uploads": 2, "gpu.uploadBytes": 4004, "gpu.readbacks": 1, "gpu.readBytes": 4000, "gpu.dispatches": 1, "gpu.submits": 2, "gpu.buffers": 1, "gpu.buffersRead": 1}
    ok = r.returncode == 0 and len(frames) == 3 and frames[1] == want and frames[2] == want and recs[0].get("counters", {}).get("gpu.readbacks") == 3
    return ok, f"{r.stdout}{r.stderr}\n  {out.read_text() if out.exists() else ''}"


GPU_PASSES_SRC = """import "std/gpu"
var g = gpu.open({headless: true, width: 64, height: 64})
gpu fn twice(x: num): num { var s = x  for i in 0..200 { s = s * 1.0001 + 0.5 } return s }
var xs = f32s(1 << 16)
for f in 0..20 { g.map(twice, xs, [])  frameMark() }
print(xs[3])
"""


GPU_ABLATE_SRC = """import "std/gpu"
var g = gpu.open({headless: true, width: 1024, height: 1024})
type Tri = {position: vec4f, shade: num}
gpu vertex fn triVs(v: VertexIn): Tri {
  var pts = [vec2f(-1, -1), vec2f(3, -1), vec2f(-1, 3)]
  var p = pts[v.index]
  return {position: vec4f(p, 0, 1), shade: p.x * 0.25 + 0.25}
}
gpu fragment fn triFs(o: Tri, f: FragmentIn): vec4f {
  var s = o.shade
  for i in 0..300 { s = s * 1.0001 + 0.0001 }
  return vec4f(s, f.coord.y / 1024, 0, 1)
}
var p = g.render({vertex: triVs, fragment: triFs})
for i in 0..10 { g.frame(0x102030).draw(p, nil, 3)  var px = g.pixels()  frameMark() }
"""


def runner_profile_gpupasses(exe):
    """fut --profile with std/gpu, where the device has timestamp-query: each pass's GPU time, by its gpu fn's name,
    and each frame's; the device's Metal counter sets."""
    if exe.suffix == ".wasm" or not (ROOT / "build" / "libfutgpu.dylib").exists():
        return True, ""  # (natively, with the GPU library: python3 build.py gpu)
    d = ROOT / "build" / "profile" / ("profile_gpupasses_" + exe.name)
    tree(d, {"p.fut": GPU_PASSES_SRC, "a.fut": GPU_ABLATE_SRC})
    out = d / "p.prof"
    r = subprocess.run([str(exe), "--profile", str(out), str(d / "p.fut")], capture_output=True, text=True, timeout=120)
    recs = [json.loads(l) for l in out.read_text().splitlines()] if out.exists() else []
    dev = next((x for x in recs if x.get("type") == "gpuDevice"), None)
    if r.returncode == 0 and dev is None:
        return True, ""  # (no timestamp-query on this device)
    pas = next((x for x in recs if x.get("type") == "gpuPass"), {})
    fr = next((x for x in recs if x.get("type") == "gpuFrames"), {})
    ok = (r.returncode == 0 and dev.get("quantized") is False and pas.get("name") == "twice" and pas.get("passes") == 20
          and pas.get("ms", 0) > 0 and fr.get("n") == 20)
    # fut --gpu-ablate: shading nothing, or a quarter of the frame, takes the GPU less time
    a = subprocess.run([str(exe), "--profile", str(d / "a.prof"), "--gpu-ablate", "fragment,quarter", str(d / "a.fut")], capture_output=True, text=True, timeout=120)
    abl = {x["mode"]: x for x in (json.loads(l) for l in (d / "a.prof").read_text().splitlines()) if x.get("type") == "gpuAblation"} if a.returncode == 0 else {}
    ok = ok and all(m in abl and 0 <= abl[m]["gpuP50"][1] < abl[m]["gpuP50"][0] for m in ("fragment", "quarter"))
    return ok, f"{r.stdout}{r.stderr}\n  {dev}\n  {pas}\n  {fr}\n  {a.stderr} {abl}"


MAP_GPU_SRC = """import "std/math"
var scale = 3
gpu fn shade(x: num): num { return math.sin(x) * 0.5 }
gpu fn tint(x: num, k: num): num { return x * k }
fn add(a, b) { return a + b }
fn lerp(a, b, t) { return a + (b - a) * t }
fn wave(x) { return shade(x) + add(x, 1) }
fn greet(name) { print("hi {name}") return 1 }
fn fact(n) { if n <= 1 { return 1 } return n * fact(n - 1) }
fn scaled(x) { return x * scale }
for i in 0..3000 { var y = add(i, 2) }
frameMark()
print(lerp(0, 1, 0.5))
"""


def runner_map_gpu(exe):
    """fut map --gpu: which functions are gpu fns, could be (and how exact: the same bits, within tolerance, or
    order-dependent), or couldn't (and the line that stops them); with --profile, how hot each is."""
    if exe.suffix == ".wasm":
        return True, ""  # (natively: fut map is the CLI's)
    d = ROOT / "build" / "profile" / ("map_gpu" + exe.suffix)
    tree(d, {"c.fut": MAP_GPU_SRC})
    src, prof = d / "c.fut", d / "c.prof"
    p = subprocess.run([str(exe), "--profile", str(prof), str(src)], capture_output=True, text=True, timeout=60)
    r = subprocess.run([str(exe), "map", "--gpu", "--json", "--profile", str(prof), str(src)], capture_output=True, text=True, timeout=60)
    fns = {x["name"]: x for x in (json.loads(l) for l in r.stdout.splitlines()) if x.get("type") == "fn" and x.get("file", "").endswith("c.fut")}
    g = lambda n, k: fns.get(n, {}).get(k)
    ok = (p.returncode == 0 and r.returncode == 0 and g("tint", "gpu") == "fn" and g("tint", "exact") == "exact"
          and g("shade", "exact") == "tolerance" and g("add", "gpu") == "could" and g("add", "exact") == "exact" and g("add", "calls") == 3000
          and g("lerp", "exact") == "tolerance" and g("wave", "exact") == "tolerance" and g("wave", "exactLine") == 3
          and g("greet", "gpu") == "no" and g("fact", "gpu") == "no" and g("scaled", "gpu") == "no" and g("scaled", "gpuWhyLine") == 10)
    t = subprocess.run([str(exe), "map", "--gpu", "--profile", str(prof), str(src)], capture_output=True, text=True, timeout=60)
    ok = ok and "fn add(a, b)" in t.stdout and "3000 a frame: a candidate" in t.stdout
    return ok, f"{r.stdout}{r.stderr}\n  {t.stdout}"


PARITY_SRC = """import "std/gpu"
var g = gpu.open({headless: true, width: 8, height: 8, parity: 2})
gpu fn twice(x: num, k: num): num { return x * k + 1 }
var xs = f32s(256)
for i in 0..256 { xs[i] = i * 0.731 }
for f in 0..4 { g.map(twice, xs, [2]) }
print(json(g.parityLog))
"""

BUFFERS_SRC = """import "std/gpu"
gpu fn spin(x: num, k: num): num { return x * k }
var g = gpu.open({headless: true, width: 8, height: 8})
var kept = g.storage(f32s([1, 2, 3, 4]))
var shown = g.vertices(f32s(64))
for i in 0..3 {
  g.map(spin, kept, [2])
  shown.write(f32s(64))
}
print(kept.read(nil)[0])
"""


def runner_profile_parity(exe):
    """std/gpu's parity check (gpu.open({parity: n})): every nth g.map also runs on the CPU, and the bits are
    compared; a profile gets each check, fut map --gpu the result per gpu fn. And where std/gpu's buffers go."""
    if exe.suffix == ".wasm" or not (ROOT / "build" / "libfutgpu.dylib").exists():
        return True, ""  # (natively, with the GPU library: python3 build.py gpu)
    d = ROOT / "build" / "profile" / ("profile_parity" + exe.suffix)
    tree(d, {"p.fut": PARITY_SRC, "b.fut": BUFFERS_SRC})
    prof = d / "p.prof"
    r = subprocess.run([str(exe), "--profile", str(prof), str(d / "p.fut")], capture_output=True, text=True, timeout=120)
    log = json.loads(r.stdout or "{}").get("twice", {})
    recs = [json.loads(l) for l in prof.read_text().splitlines()] if prof.exists() else []
    checks = [x for x in recs if x.get("type") == "parity"]
    m = subprocess.run([str(exe), "map", "--gpu", "--profile", str(prof), str(d / "p.fut")], capture_output=True, text=True, timeout=60)
    ok = (r.returncode == 0 and log.get("checks") == 2 and log.get("elements") == 512 and log.get("differ") == 0
          and len(checks) == 2 and "the same bits on the profiled GPU (512 values checked)" in m.stdout)
    bprof = d / "b.prof"
    b = subprocess.run([str(exe), "--profile", str(bprof), str(d / "b.fut")], capture_output=True, text=True, timeout=120)
    bufs = {x["site"].rsplit("/", 1)[-1]: x for x in (json.loads(l) for l in bprof.read_text().splitlines()) if x.get("type") == "buffer"} if bprof.exists() else {}
    k, s = bufs.get("b.fut:4", {}), bufs.get("b.fut:5", {})
    ok = (ok and b.returncode == 0 and b.stdout == "8\n" and k.get("dispatches") == 3 and k.get("cpuReads") == 1 and k.get("cpuWrites") == 1
          and s.get("cpuWrites") == 4 and s.get("cpuWriteBytes") == 1024 and s.get("dispatches") == 0 and "b.fut:7" in bufs)
    bm = subprocess.run([str(exe), "map", "--json", "--profile", str(bprof), str(d / "b.fut")], capture_output=True, text=True, timeout=60)
    ok = ok and 'b.fut:4","flow":"read back"' in bm.stdout and 'b.fut:7","flow":"stays on the GPU"' in bm.stdout
    return ok, f"{r.stdout}{r.stderr}\n  {m.stdout}\n  {b.stdout}{b.stderr}\n  {bufs}"


EVIDENCE_SRC = """var pos = 0.1
var vel = 1.0
fn step(p, v, dt) { return p + v * dt }
fn bounce(p) { return p > 10 ? 20 - p : p }
for f in 0..20 {
  for i in 0..100 { pos = bounce(step(pos, vel + random() * 0.001, 0.0137)) }
  frameMark()
}
print(pos)
"""


def runner_profile_evidence(exe):
    """fut --replay log --profile out --evidence f: f run in f64 and as a gpu fn would (f32) on the replay's inputs,
    the largest difference, and the first frame where the program's state parts from the f64 run's."""
    if exe.suffix == ".wasm":
        return True, ""  # (natively: a run per side is a process per side)
    d = ROOT / "build" / "profile" / ("profile_evidence" + exe.suffix)
    tree(d, {"e.fut": EVIDENCE_SRC})
    src, log, prof = d / "e.fut", d / "e.log", d / "e.prof"
    rec = subprocess.run([str(exe), "--record", str(log), str(src)], capture_output=True, text=True, timeout=60)
    r = subprocess.run([str(exe), "--replay", str(log), "--profile", str(prof), "--evidence", "step", str(src)], capture_output=True, text=True, timeout=120)
    recs = [json.loads(l) for l in prof.read_text().splitlines()] if prof.exists() else []
    ev = next((x for x in recs if x.get("type") == "evidence"), {})
    pt = next((x for x in recs if x.get("type") == "parted"), {})
    ok = (rec.returncode == 0 and r.returncode == 0 and ev.get("name") == "step" and ev.get("calls") == 2000
          and 0 < ev.get("maxRel", 0) < 1e-6 and pt.get("frames") == 20 and pt.get("frame") == 0)
    return ok, f"{r.stdout}{r.stderr}\n  {recs[-3:]!r}"


WARM_SRC = """fn step(a, b) { return a * 0.5 + b }
var s = 0
for i in 0..N { s = step(s, i) }
print(s > 0)
"""


def runner_profile_warm(exe):
    """fut --warm run.prof: the functions the profiled run took to tier 2 start nearly hot (SEED_CALLS calls from it),
    so a run that calls step 40 times tiers it, and the same run without the profile doesn't."""
    if exe.suffix == ".wasm":
        return True, ""  # (natively: a profiled run, then a warm one and a cold one)
    d = ROOT / "build" / "profile" / ("profile_warm" + exe.suffix)
    tree(d, {"hot.fut": WARM_SRC.replace("N", "3000"), "w.fut": WARM_SRC.replace("N", "40")})
    prof = d / "w.prof"
    p = subprocess.run([str(exe), "--profile", str(prof), str(d / "hot.fut")], capture_output=True, text=True, timeout=60)
    warm = subprocess.run([str(exe), "-v", "--warm", str(prof), str(d / "w.fut")], capture_output=True, text=True, timeout=60)
    cold = subprocess.run([str(exe), "-v", str(d / "w.fut")], capture_output=True, text=True, timeout=60)
    text = prof.read_text() if prof.exists() else ""
    ok = (p.returncode == 0 and '{"type":"tier","name":"step"}' in text and "tier 2: step" in warm.stdout + warm.stderr
          and "tier 2: step" not in cold.stdout + cold.stderr)
    return ok, f"{p.stderr}{warm.stdout}{warm.stderr}\n  cold: {cold.stderr[-300:]}"


HITCH_SRC = """fn work(n) { var s = 0  for i in 0..n { s += i % 7 } return s }
var keep = []
for f in 0..30 {
  work(20000)
  if f == 20 { for i in 0..300000 { keep.push([i, i + 1]) } keep = [] }
  frameMark()
}
var c = channel(2)
fn feed(c) { for i in 0..5 { c.send([1, 2, 3]) } }
var t = spawn feed(c)
for i in 0..5 { c.recv() }
t.join()
"""


def runner_profile_hitch(exe):
    """fut --profile: a frame much slower than the median gets a hitch record naming what happened in it (here, the
    collections its garbage caused); events sums each kind; isolates' sends and spawns are counted, with their bytes."""
    if exe.suffix == ".wasm":
        return True, ""  # (natively: collections at the same frame every run)
    d = ROOT / "build" / "profile" / ("profile_hitch" + exe.suffix)
    tree(d, {"h.fut": HITCH_SRC})
    prof = d / "h.prof"
    r = subprocess.run([str(exe), "--profile", str(prof), str(d / "h.fut")], capture_output=True, text=True, timeout=60)
    recs = [json.loads(l) for l in prof.read_text().splitlines()] if prof.exists() else []
    head = recs[0] if recs else {}
    cs = head.get("counters", {})
    ev = next((x for x in recs if x.get("type") == "events"), {})
    hitch = next((x for x in recs if x.get("type") == "hitch" and x.get("n") == 20), {})
    ok = (r.returncode == 0 and cs.get("isolate.sends") == 5 and cs.get("isolate.spawns") == 1 and cs.get("isolate.sendBytes", 0) > 0
          and cs.get("gc.collections", 0) >= 1 and "gc" in ev.get("kinds", {})
          and any(e["kind"] == "gc" and "KB kept" in e.get("name", "") for e in hitch.get("events", [])))
    return ok, f"{r.stderr}\n  {head!r}\n  {ev!r}\n  {hitch!r}"


ABLATE_SRC = """var count = 0
fn heavy(x) { var s = 0  for i in 0..3000 { s += (x * i) % 13 } return s }
fn bump(x) { count += 1  return x + 1 }
var total = 0
for f in 0..20 {
  for k in 0..200 { total += heavy(k) + bump(k) }
  frameMark()
}
print(total + count)
"""
ABLATE_SHAPED_SRC = """fn shape(k) {
  var xs = f32s(64)
  for i in 0..64 { xs[i] = (k * i) % 17 }
  var s = 0
  for i in 0..2000 { s += (k * i) % 7 }
  return {k: k, xs: xs, parts: [s, "p{k}", nil, true, {deep: [1.5, false]}]}
}
var total = 0
for f in 0..10 {
  for k in 0..50 { var r = shape(k)  total += r.xs[3] + r.parts[0] + len(r.parts[1]) + (r.parts[3] ? 1 : 0) + r.parts[4].deep[0] }
  frameMark()
}
print(total)
"""
CAUSAL_SRC = """fn heavy(n) { var s = 0  for i in 0..n { s += (i * 7) % 13 } return s }
fn side(n) { var s = 0  for i in 0..n { s += (i * 3) % 11 } return s }
var total = 0
for f in 0..30 {
  var t = spawn heavy(400000)
  total += side(100000)
  total += t.join()
  frameMark()
}
print(total)
"""


def runner_profile_whatif(exe):
    """fut --ablate f (a replay returning f's recorded results: what its work costs; an impure f leaves the
    recording) and fut --causal f (Coz: the frame rate were f faster, with the isolate waited on sped up and the
    one off the critical path not)."""
    if exe.suffix == ".wasm":
        return True, ""  # (child runs, and isolates on threads: the native binary's)
    d = ROOT / "build" / "profile" / ("profile_whatif" + exe.suffix)
    tree(d, {"a.fut": ABLATE_SRC, "c.fut": CAUSAL_SRC, "s.fut": ABLATE_SHAPED_SRC})
    log, prof = d / "a.log", d / "a.prof"
    out = []
    r = subprocess.run([str(exe), "--record", str(log), str(d / "a.fut")], capture_output=True, text=True, timeout=60)
    abl = {}
    if r.returncode == 0:
        r = subprocess.run([str(exe), "--replay", str(log), "--profile", str(prof), "--ablate", "heavy", str(d / "a.fut")], capture_output=True, text=True, timeout=120)
        abl = next((json.loads(l) for l in prof.read_text().splitlines() if '"ablation"' in l), {}) if prof.exists() else {}
    impure = subprocess.run([str(exe), "--replay", str(log), "--profile", str(d / "b.prof"), "--ablate", "bump", str(d / "a.fut")], capture_output=True, text=True, timeout=120)
    # a result of lists, maps and an f32s comes back the same (shaped)
    shaped = {}
    if subprocess.run([str(exe), "--record", str(d / "s.log"), str(d / "s.fut")], capture_output=True, timeout=60).returncode == 0:
        sp = d / "s.prof"
        sr = subprocess.run([str(exe), "--replay", str(d / "s.log"), "--profile", str(sp), "--ablate", "shape", str(d / "s.fut")], capture_output=True, text=True, timeout=120)
        shaped = next((json.loads(l) for l in sp.read_text().splitlines() if '"ablation"' in l), {}) if sp.exists() else {}
        out.append(f"shaped: {sr.stderr[-300:]} {shaped!r}")
    out.append(f"{r.stderr}\n  {abl!r}\n  impure: {impure.returncode} {impure.stderr[-300:]!r}")
    gains = {}
    for f in ("heavy", "side"):
        p = d / f"c_{f}.prof"
        c = subprocess.run([str(exe), "--profile", str(p), "--causal", f, "--speedups", "50", str(d / "c.fut")], capture_output=True, text=True, timeout=120)
        recs = [json.loads(l) for l in p.read_text().splitlines() if '"causal"' in l] if p.exists() and c.returncode == 0 else []
        gains[f] = next((x["gain"] for x in recs if x["speedup"] == 50), None)
        out.append(f"{f}: {c.stderr} {recs!r}")
    # f tiers up as it would unprofiled, its calls still timed (and in code that inlines it)
    hot = d / "hot.fut"
    hot.write_text("fn work(n) { var s = 0  for i in 0..n { s += (i * 7) % 13 } return s }\nfn step(k) { return work(200) + k }\n"
                   "var total = 0\nfor f in 0..40 {\n  for k in 0..300 { total += step(k) }\n  frameMark()\n}\nprint(total)\n")
    h = subprocess.run([str(exe), "-v", "--profile", str(d / "hot.prof"), "--pass", "wall", "--causal", "work", "--causal-as", "0.5", str(hot)],
                       capture_output=True, text=True, timeout=120)
    hrec = next((json.loads(l) for l in (d / "hot.prof").read_text().splitlines() if '"causal"' in l), {}) if (d / "hot.prof").exists() else {}
    out.append(f"tiered: {h.stdout!r} {h.stderr[-600:]} {hrec!r}")
    ok = (h.stdout == "16050000\n" and "tier 2: work" in h.stderr and hrec.get("calls") == 12000
          and abl.get("calls") == 4000 and abl.get("sameEnd") is True and abl.get("share", 0) > 0.5
          and shaped.get("calls") == 500 and shaped.get("sameEnd") is True
          and impure.returncode != 0 and "isn't pure" in impure.stderr
          and gains["heavy"] is not None and gains["heavy"] > 0.4 and gains["side"] is not None and abs(gains["side"]) < 0.25)
    return ok, "\n".join(out)


TOOLS_SRC = """fn leaf(x) {{ return x % 7{plus} }}
fn mid(n) {{ var s = 0  for i in 0..n {{ s += leaf(i) }} return s }}
fn other(n) {{ var s = 0  for i in 0..n {{ s += i }} return s }}
for k in 0..10 {{ mid(100) other({n}) frameMark() }}
"""
CPUPROFILE = {"nodes": [{"id": 1, "callFrame": {"functionName": "(root)"}, "children": [2, 5]},
                        {"id": 2, "callFrame": {"functionName": "<top>@0000000001"}, "children": [3]},
                        {"id": 3, "callFrame": {"functionName": "mid@0000000007"}, "children": [4]},
                        {"id": 4, "callFrame": {"functionName": "leaf@0000000009"}},
                        {"id": 5, "callFrame": {"functionName": "(idle)"}}],
              "startTime": 0, "endTime": 2000000, "samples": [3, 4, 4, 4, 5, 2], "timeDeltas": [1, 1, 1, 1, 1, 1]}


def runner_profile_tools(exe):
    """fut profile diff (why a function moved: its code, its callees, or neither), fut profile import (a .cpuprofile's
    fut functions), FUT_PERF_MAP's /tmp/perf-<pid>.map, and --keep-if-slower (a session's log kept only if slow)."""
    if exe.suffix == ".wasm":
        return True, ""  # (the tools are the native binary's)
    d = ROOT / "build" / "profile" / ("profile_tools" + exe.suffix)
    tree(d, {"a/g.fut": TOOLS_SRC.format(plus="", n=100), "b/g.fut": TOOLS_SRC.format(plus=" + 1", n=500),
             "c.cpuprofile": json.dumps(CPUPROFILE)})
    run = lambda *a, **k: subprocess.run([str(exe), *map(str, a)], capture_output=True, text=True, timeout=60, **k)
    pa, pb = d / "a.prof", d / "b.prof"
    run("--profile", pa, d / "a/g.fut"), run("--profile", pb, d / "b/g.fut")
    diff = run("profile", "diff", pa, pb, "--json")
    rows = {x["name"]: x for x in map(json.loads, diff.stdout.splitlines()) if x.get("type") == "fn"}
    ok = (rows.get("other", {}).get("code") == "unchanged" and rows["other"].get("iters") == [1000, 5000]
          and rows.get("leaf", {}).get("code") == "changed" and rows.get("mid", {}).get("code") == "callees changed")
    imp = run("profile", "import", d / "c.cpuprofile", "-o", d / "c.prof")
    recs = [json.loads(l) for l in (d / "c.prof").read_text().splitlines()] if imp.returncode == 0 else []
    fns = {x["name"]: x for x in recs if x.get("type") == "fn"}
    ok = ok and recs[0].get("samples") == 5 and fns.get("leaf", {}).get("self") == 3 and fns.get("mid", {}).get("total") == 4 \
        and any(x.get("stack") == "<top>;mid;leaf" and x.get("n") == 3 for x in recs)
    p = subprocess.Popen([str(exe), str(d / "a/g.fut")], stdout=subprocess.DEVNULL, env=dict(os.environ, FUT_PERF_MAP="1"))
    p.wait(timeout=60)
    m = Path(f"/tmp/perf-{p.pid}.map")
    perf = m.read_text() if m.exists() else ""
    m.unlink(missing_ok=True)
    ok = ok and p.returncode == 0 and " mid (" in perf and " leaf (" in perf
    for f in ("s.log", "s.prof", "t.log", "t.prof"):
        (d / f).unlink(missing_ok=True)
    run("--record", d / "s.log", "--profile", d / "s.prof", "--pass", "wall", "--keep-if-slower", "100000", d / "a/g.fut")
    run("--record", d / "t.log", "--profile", d / "t.prof", "--pass", "wall", "--keep-if-slower", "0.000001", d / "a/g.fut")
    ok = ok and not (d / "s.log").exists() and not (d / "s.prof").exists() and (d / "t.log").exists() and (d / "t.prof").exists()
    return ok, f"{diff.stdout}{diff.stderr}\n  {imp.stderr} {recs!r}\n  perf map: {perf[:300]!r}"


PASSES_SRC = """var scores = []
fn roll() { return floor(random() * 100) }
fn sim(n) {
  var s = 0
  for i in 0..n { s += roll() % 7 }
  return s
}
for f in 0..4 {
  scores.push(sim(100000))
  frameMark()
}
print(len(scores))
"""


def runner_profile_passes(exe):
    """fut --replay log --profile out --passes counts,samples,wall: a run per pass from the same log, each ending in
    the same state (the header's fingerprint), which unreplayed runs of a random program don't."""
    if exe.suffix == ".wasm":
        return True, ""  # (natively: a run per pass is a process per pass)
    d = ROOT / "build" / "profile" / ("profile_passes" + exe.suffix)
    tree(d, {"p.fut": PASSES_SRC})
    src, log, out = d / "p.fut", d / "p.log", d / "p.prof"
    rec = subprocess.run([str(exe), "--record", str(log), str(src)], capture_output=True, text=True, timeout=60)
    r = subprocess.run([str(exe), "--replay", str(log), "--profile", str(out), "--passes", "counts,samples,wall", "--repeat", "2", str(src)], capture_output=True, text=True, timeout=120)
    heads = [json.loads(l) for l in out.read_text().splitlines() if '"type":"profile"' in l] if out.exists() else []
    lone = subprocess.run([str(exe), "--profile", str(out), "--passes", "counts", str(src)], capture_output=True, text=True, timeout=60)
    a, b = (subprocess.run([str(exe), "--profile", str(d / f"{k}.prof"), "--pass", "wall", str(src)], capture_output=True, text=True, timeout=60) for k in "ab")
    sa, sb = (json.loads((d / f"{k}.prof").read_text().splitlines()[0])["state"] for k in "ab")
    ok = (rec.returncode == 0 and r.returncode == 0 and r.stdout == "4\n" and [h["pass"] for h in heads] == ["counts", "samples", "wall"]
          and len({h["state"] for h in heads}) == 1 and heads[1].get("runs") == 2 and lone.returncode == 2 and "--replay" in lone.stderr and sa != sb)
    return ok, f"{r.stdout!r} {r.stderr!r}\n  heads: {heads!r}\n  states: {sa} {sb}"


SAMPLES_SRC = """fn spin(n) {
  var s = 0
  for i in 0..n { s += i % 7 }
  return s
}
fn work(k, n) {
  var t = 0
  for i in 0..k { t += spin(n) }
  return t
}
fn main() { print(work(40, 2000000) > 0) }
"""


def runner_profile_samples(exe):
    """fut --profile out --pass samples: where time goes, sampled on the threads running isolates (natively): each
    function's own samples and its callers', lines, and stacks for flame graphs. wasm can't be interrupted, and says so."""
    d = ROOT / "build" / "profile" / ("profile_samples" + exe.suffix)
    tree(d, {"s.fut": SAMPLES_SRC})
    out = d / "s.prof"
    r = subprocess.run([*runner(exe), "--profile", str(out), "--pass", "samples", str(d / "s.fut")], capture_output=True, text=True, timeout=120)
    if exe.suffix == ".wasm":
        return r.returncode == 2 and "can't be interrupted" in r.stderr, r.stderr
    recs = [json.loads(l) for l in out.read_text().splitlines()] if out.exists() else []
    head = recs[0] if recs else {}
    fns = {x["name"]: x for x in recs if x.get("type") == "fn"}
    stacks = {x["stack"]: x["n"] for x in recs if x.get("type") == "stack"}
    spin, work = fns.get("spin", {}), fns.get("work", {})
    ok = (r.returncode == 0 and head.get("pass") == "samples" and head.get("samples", 0) >= 50 and spin.get("self", 0) > head["samples"] / 2
          and work.get("total") == head["samples"] - head["outside"] - fns.get("main", {}).get("self", 0) and stacks.get("main;work;spin", 0) > 0
          and spin.get("line") == 1 and spin.get("end") == 5 and len(spin.get("hash", "")) == 12
          and any(x.get("type") == "line" and x["line"] == 3 for x in recs))
    return ok, f"{r.stderr}\n  {out.read_text() if out.exists() else ''}"


def runner_lsp(exe):
    r = subprocess.run([sys.executable, str(ROOT / "tests" / "lsp_test.py"), str(exe)],
                       capture_output=True, text=True, timeout=60)
    return r.returncode == 0, (r.stdout + r.stderr).strip()


RUNNER_TESTS = [("std/math: within 1 ulp of libm, exact cases exact", runner_fmath),
                ("wasm reloads: a client without sources applies a server's patches", runner_reloc),
                ("fetch idleTimeout: a silent server fails fast, a trickling one doesn't", runner_fetch_idle),
                ("background calls: spawn fetch/exec/sleep, waitAny, cancel", runner_background),
                ("fut --record / --replay: the same run again, sleeps skipped", runner_replay),
                ("fut --profile: exact counts per function, the same on every platform", runner_profile),
                ("fut --profile --pass samples: time by function, line and stack", runner_profile_samples),
                ("fut --profile: per-frame steps, allocations and histograms", runner_profile_frames),
                ("fut --profile: allocation sites and survival", runner_profile_sites),
                ("expect allocs: a failure names what was made", runner_allocs_made),
                ("OSR: one compile for several loops", runner_osr_once),
                ("fut perf: bad patterns in hot code", runner_perf),
                ("fut --profile --time f,g: exact times for chosen functions", runner_profile_time),
                ("fut --profile: counters per frame, and gpu fns run on the CPU", runner_profile_counters),
                ("fut --profile: std/gpu's uploads, readbacks and dispatches per frame", runner_profile_gpu),
                ("std/gpu parity checks, and where its buffers go", runner_profile_parity),
                ("fut --evidence f: f in f64 and f32 on a replay, and where the runs part", runner_profile_evidence),
                ("fut --warm run.prof: what the profiled run took to tier 2 starts nearly hot", runner_profile_warm),
                ("fut profile diff and import, FUT_PERF_MAP, --keep-if-slower", runner_profile_tools),
                ("fut --profile with std/gpu: each pass's GPU time (timestamp-query), by gpu fn", runner_profile_gpupasses),
                ("fut --ablate f and --causal f: what f costs, and what speeding it up would give", runner_profile_whatif),
                ("fut --profile: a slow frame's hitch record names its collections; isolates' sends counted", runner_profile_hitch),
                ("fut map --gpu: could each function be a gpu fn, how exact, how hot", runner_map_gpu),
                ("fut --profile --passes: a replay per pass, all ending in the same state", runner_profile_passes),
                ("fut test --json: statuses, details, output", runner_json),
                ("fut test: parallel processes, native fallback, timeouts", runner_parallel),
                ("packages: names, interfaces, boundaries, versions", runner_packages),
                ("fut map: packages, files, declarations", runner_map),
                ("fut map --budget and names: less detail past the budget, fuzzy names", runner_map_budget),
                ("fut map --effects: what each function does", runner_map_effects),
                ("fut refs and check: field writes without execution", runner_refs),
                ("fut lsp: diagnostics, navigation, rename and editor features over stdio", runner_lsp),
                ("foreign modules: js, wasm, c", runner_modules),
                ("fut test: tests first, filter, compile error, todo()", runner_text),
                ("fut api: interfaces written, checked by fut test", runner_api),
                ("fut init: a new package that runs and passes its test", runner_init),
                ("fut fmt: tokens, idempotence, file and stdin modes", runner_fmt),
                ("args() and listDir(): the command line after the file, a directory", runner_args),
                ("files, stdin lines, stderr and exit(): fileInfo makeDir removeFile appendFile realPath cwd readLine printErr", runner_files),
                ("processes and signals: startProcess readOutput waitProcess killProcess processId waitSignal; bytes to exec and files", runner_procs),
                ("tools/ts: the TypeScript translator's tests, and its output against Node's", runner_ts),
                ("docs/spec.md: every fut block passes", runner_spec),
                ("error codes: registered, used, raised, explained", runner_codes),
                ("fut test --changed: reruns what an edit affects", runner_changed),
                ("std: imports without dep, names, property tests, pure externs", runner_std),
                ("web/site.mjs: a page as a static site that runs from its own files", runner_site),
                ("Cloudflare Workers: serve, libraries and test shards from patches", runner_worker),
                ("fut bundle: a macOS app runs its program from a patch, on its own libraries", runner_bundle),
                ("fut --publish: fut-run follows a chain of patches as its program runs", runner_publish),
                ("FUT_DEOPT_STRESS: the optimizing tier's tests, one check in three failing at random", runner_stress)]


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
