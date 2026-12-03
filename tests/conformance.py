"""Conformance: each typed expression below runs every way wika runs it, and must give the same bits.

Ways: t1 (plain tier 1), opt (plain optimizing tier), call (GPU function called on the CPU), dispatch (CPU compute
dispatch), tree (the same call with the evaluator forced on), lanes (the same dispatch with the evaluator forced on),
wgsl (the same compute fn on the GPU through std/gpu, when the device bridge is built: python3 build.py gpu).

Each case says how its ways agree today: "same" (all of them), or "split" (the plain ways, t1 and opt, agree with
each other and the gpu ways with each other, but not across). Step 3 of docs/typing.md (one meaning per type) turned
the splits into sames; num_arith stays split by design: a plain num is f64, and a gpu fn has no f64 (num there is
f32). Within a side, ways never disagree. "cpu": every way but the device's is the same; the device's f32 arithmetic
may contract a * b + c into one fma and divides to 2.5 ulp (WGSL allows both), so it is shown, not compared.

  python3 tests/conformance.py [build/wika] [--show]
"""
import os
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

# name, parameters, result, body, inputs, agreement
CASES = [
    ("u32_add", "a: u32, b: u32", "u32", "return a + b", [(1, 2), (4294967295, 1), (4000000000, 500000000)], "same"),
    ("u32_mul", "a: u32, b: u32", "u32", "return a * b", [(3, 5), (65536, 65536), (4294967295, 4294967295)], "same"),
    ("u32_sub", "a: u32, b: u32", "u32", "return a - b", [(5, 3), (0, 1), (16777217, 1)], "same"),
    ("u32_div", "a: u32, b: u32", "u32", "return a / b", [(7, 2), (4294967295, 3), (16777217, 1)], "same"),
    ("u32_mod", "a: u32, b: u32", "u32", "return a % b", [(7, 3), (4294967295, 10), (5, 7)], "same"),
    ("u32_bits", "a: u32, b: u32", "u32", "return (a & b) | (a ^ 255)", [(0xF0F0, 0xFF), (4294967295, 12345)], "same"),
    ("u32_shl", "a: u32, b: u32", "u32", "return a << b", [(1, 4), (1, 31), (3, 31)], "same"),
    ("u32_shr", "a: u32, b: u32", "u32", "return a >> b", [(4294967295, 4), (256, 8)], "same"),
    ("u32_cmp", "a: u32, b: u32", "u32", "return a < b ? 1 : 0", [(1, 2), (2, 1), (4294967295, 0)], "same"),
    ("u32_loop", "a: u32, b: u32", "u32", "var s: u32 = b for i in 0..a { s = s * 31 + i } return s", [(3, 1), (10, 7)], "same"),
    ("i32_add", "a: i32, b: i32", "i32", "return a + b", [(-7, 2), (2147483647, 1), (-2147483648, -1)], "same"),
    ("i32_sub", "a: i32, b: i32", "i32", "return a - b", [(-7, 2), (-2147483648, 1)], "same"),
    ("i32_mul", "a: i32, b: i32", "i32", "return a * b", [(-7, 3), (65536, 65536)], "same"),
    ("i32_div", "a: i32, b: i32", "i32", "return a / b", [(-7, 2), (7, 2), (-2147483648, -1)], "same"),
    ("i32_mod", "a: i32, b: i32", "i32", "return a % b", [(-7, 2), (7, -2), (-8, 4)], "same"),
    ("i32_shr", "a: i32, b: u32", "i32", "return a >> b", [(-8, 1), (-1, 31), (1024, 3)], "same"),
    ("f32_arith", "a: f32, b: f32", "f32", "return a * b + 1", [(2, 3), (0.1, 0.2), (16777217, 1)], "cpu"),
    ("f32_div", "a: f32, b: f32", "f32", "return a / b", [(1, 3), (6, 2), (1, 0)], "cpu"),
    ("f32_mod", "a: f32, b: f32", "f32", "return a % b", [(7.5, 2), (-7.5, 2), (0.3, 0.1)], "cpu"),
    ("f32_lit", "a: f32", "f32", "return a * 0.1 - 0.3", [(3,), (1e10,)], "cpu"),
    ("f32_cmp", "a: f32", "u32", "var x = a if x == 0.1 { return 1 } return x < 0.1 ? 2 : 0", [(0.1,), (0.09,), (1,)], "same"),
    ("u32_local", "a: u32", "u32", "var x = a return x + 1", [(4294967295,), (1,)], "same"),
    ("u32_mutable", "a: u32, b: u32", "u32", "var x = a for i in 0..b { x += 1 } return x", [(4294967295, 2), (1, 3)], "same"),
    ("f32_mutable", "a: f32, b: u32", "f32", "var x = a for i in 0..b { x += 0.1 } return x", [(0, 10), (1, 3)], "cpu"),
    ("f32_loop", "a: f32, b: u32", "f32", "var s: f32 = a for i in 0..b { s = s * 1.5 + 0.1 } return s", [(0.2, 5), (1, 20)], "cpu"),
    ("f32_conv", "a: u32", "f32", "return f32(a) / 3", [(16777217,), (7,)], "cpu"),
    ("num_arith", "a: num, b: num", "num", "return a * b + 1", [(2, 3), (0.1, 0.2), (16777217, 1)], "split"),
    ("u64_mul", "a: u64, b: u64", "u64", "return a * b + 1", [(3, 5), (18446744073709551615, 18446744073709551615), (4294967297, 4294967297)], "same"),
    ("u64_divmod", "a: u64, b: u64", "u64", "return a / b + a % b", [(18446744073709551615, 7), (5, 0), (9007199254740993, 2)], "same"),
    ("u64_shift", "a: u64, b: u32", "u64", "return (a << b) ^ (a >> b)", [(18446744073709551615, 4), (1, 63), (12345678901234567, 17)], "same"),
    ("i64_ops", "a: i64, b: i64", "i64", "return a / b - a % b", [(-7, 2), (-9223372036854775808, -1), (9223372036854775807, -3)], "same"),
    ("u64_large_literal", "a: u64", "u64", "var k: u64 = 18446744073709551614 return a + k + 0xFFFFFFFFFFFFFFFD", [(0,), (1,), (9007199254740993,)], "same"),
    ("i64_large_literal", "a: i64", "i64", "var k: i64 = -9223372036854775807 return a + k", [(0,), (2,), (-2,)], "same"),
    ("u64_as_f32", "a: u64", "f32", "return f32(a)", [(18446744073709551615,), (9223372586610589697,), (16777217,)], "same"),
    ("i64_as_f32", "a: i64", "f32", "return f32(a)", [(-1,), (-4294967295,), (-9223372036854775808,)], "same"),
    ("f32_as_u64", "a: f32", "u64", "return u64(a)", [(-1.5,), (1.9,), (18446744073709551616.0,)], "same"),
    ("f32_as_i64", "a: f32", "i64", "return i64(a)", [(-2.9,), (9223372036854775808.0,), (-9223372036854775808.0,)], "same"),
    ("f32_as_u32", "a: f32", "u32", "return u32(a)", [(-1.5,), (1.9,), (4294967040.0,), (4294967296.0,), (1e30,)], "same"),
    ("f32_as_i32", "a: f32", "i32", "return i32(a)", [(-1e30,), (-2.9,), (2147483520.0,), (2147483648.0,), (1e30,)], "same"),
]
WAYS = ["t1", "opt", "call", "tree", "dispatch", "lanes", "wgsl"]
PLAIN, GPU = {"t1", "opt"}, {"call", "tree", "dispatch", "lanes", "wgsl"}
BUF = {"u32": "u32s", "i32": "i32s", "f32": "f32s", "num": "f32s", "u64": "u32s", "i64": "u32s"}  # (a num case's gpu side is f32)
WIDE = {"u64", "i64"}  # a buffer's two words each, low then high


def lit(v, t=None):
    if t in WIDE:  # (u64(x): exact past 2^53)
        return f"{t}({v})"
    return repr(v) if isinstance(v, float) else str(v)


def words(v):
    v %= 2 ** 64
    return v & 0xFFFFFFFF, v >> 32


def params(c):
    return [p.split(":")[0].strip() for p in c[1].split(",")], [p.split(":")[1].strip() for p in c[1].split(",")]


def plain_src(hot):
    out = ["fn show(f) { try { return \"{f()}\" } catch e { return \"E\" } }"]
    for i, (name, ps, res, body, rows, _) in enumerate(CASES):
        out.append(f"fn p{i}({ps}): {res} {{ {body} }}")
        _, types = params(CASES[i])
        for j, row in enumerate(rows):
            call = f"p{i}({', '.join(lit(v, t) for v, t in zip(row, types))})"
            # under WIKA_HOT=1 the first calls tier it up; the last one runs optimized code
            reps = "for r in 0..30 { show(fn() { return " + call + " }) } " if hot else ""
            out.append(f"{reps}print(\"{name} {j} \" + show(fn() {{ return {call} }}))")
    return "\n".join(out) + "\n"


def gpu_type(t):  # a gpu fn's float is f32: a case's num there
    return "f32" if t == "num" else t


def gpu_src(device):
    out = ["fn show(f) { try { return \"{f()}\" } catch e { return \"E\" } }"]
    if device:
        out += ['import "std/gpu" as gpu', "var g = gpu.open({headless: true, width: 8, height: 8})"]
    for i, (name, ps, res, body, rows, _) in enumerate(CASES):
        names, types = params(CASES[i])
        gps = ", ".join(f"{n}: {gpu_type(t)}" for n, t in zip(names, types))
        out.append(f"gpu fn g{i}({gps}): {gpu_type(res)} {{ {body} }}")
        fields = ", ".join(f"{n}: storage<list<{gpu_type(t)}>>" for n, t in zip(names, types))
        out.append(f"type Io{i} = {{{fields}, out: storage<list<{gpu_type(res)}>>}}")
        args = ", ".join(f"io.{n}[c.x]" for n in names)
        out.append(f"gpu compute(64) fn c{i}(c: ComputeIn, io: Io{i}) {{ if c.x < io.out.len() {{ io.out[c.x] = g{i}({args}) }} }}")
        n = len(rows)
        for j, row in enumerate(rows):
            out.append(f"print(\"{name} {j} call \" + show(fn() {{ return g{i}({', '.join(lit(v, t) for v, t in zip(row, types))}) }}))")
        size = lambda t: f"{2 * n if t in WIDE else n}"
        bufs = ", ".join(f"{nm}: {BUF[t]}({size(t)})" for nm, t in zip(names, types))
        out.append(f"var in{i} = {{{bufs}}}")
        for j, row in enumerate(rows):
            for nm, v, t in zip(names, row, types):
                if t in WIDE:
                    lo, hi = words(v)
                    out.append(f"in{i}.{nm}[{2 * j}] = {lo}")
                    out.append(f"in{i}.{nm}[{2 * j + 1}] = {hi}")
                else:
                    out.append(f"in{i}.{nm}[{j}] = {lit(v)}")
        out.append(f"var io{i} = {{{', '.join(f'{nm}: in{i}.{nm}' for nm in names)}, out: {BUF[res]}({size(res)})}}")
        out.append(f"gpuDispatch(c{i}, {{workgroups: 1, groups: {{Io{i}: io{i}}}}})")
        at = (lambda b: f"{{{b}[2 * j]}}:{{{b}[2 * j + 1]}}") if res in WIDE else (lambda b: f"{{{b}[j]}}")  # (words: main joins them)
        out.append(f"for j in 0..{n} {{ print(\"{name} \" + \"{{j}} dispatch \" + \"{at(f'io{i}.out')}\") }}")
        if device:
            grp = ", ".join(f"{nm}: g.storage(in{i}.{nm})" for nm in names)
            out.append(f"var ob{i} = g.storage({BUF[res]}({size(res)}))")
            out.append(f"g.run(g.compute({{entry: c{i}, groups: [g.group({{{grp}, out: ob{i}}})]}}), {n})")
            out.append(f"var back{i} = ob{i}.read({BUF[res]}({size(res)}))")
            out.append(f"for j in 0..{n} {{ print(\"{name} \" + \"{{j}} wgsl \" + \"{at(f'back{i}')}\") }}")
    return "\n".join(out) + "\n"


def run(exe, src, env, d, name):
    f = Path(d) / name
    f.write_text(src)
    p = subprocess.run([str(exe), str(f)], capture_output=True, text=True, env={**os.environ, **env}, timeout=300)
    if p.returncode != 0:
        raise RuntimeError(f"{name} failed ({p.returncode}):\n{p.stderr}\n--- source ---\n{src}")
    return p.stdout


def main(exe, show=False):
    device = (ROOT / "build" / "libwikagpu.dylib").exists() and exe.suffix != ".wasm"
    got = {}  # (case, row) -> {way: value}
    signed = {c[0]: c[2] == "i64" for c in CASES}
    with tempfile.TemporaryDirectory() as d:
        outs = [("t1", run(exe, plain_src(False), {"WIKA_OPT": "0"}, d, "t1.wika")),
                ("opt", run(exe, plain_src(True), {"WIKA_HOT": "1"}, d, "opt.wika")),
                (None, run(exe, gpu_src(device), {"WIKA_STD": str(ROOT / "std")}, d, "gpu.wika"))]
        tree = run(exe, gpu_src(False), {"WIKA_GPU_TREE": "1"}, d, "tree.wika")
        outs.append((None, "\n".join(line.replace(" call ", " tree ", 1).replace(" dispatch ", " lanes ", 1)
                                     for line in tree.splitlines())))
    for way, text in outs:
        for line in text.splitlines():
            parts = line.split(" ")
            if way:
                case, row, value = parts[0], int(parts[1]), parts[2]
                got.setdefault((case, row), {})[way] = value
            else:
                case, row, w, value = parts[0], int(parts[1]), parts[2], parts[3]
                if ":" in value:  # a u64's or i64's two words
                    lo, hi = map(int, value.split(":"))
                    v = lo + (hi << 32)
                    value = str(v - 2 ** 64 if signed[case] and v >= 2 ** 63 else v)
                got.setdefault((case, row), {})[w] = value
    bad = []
    for name, _, _, _, rows, agree in CASES:
        seen = set()
        for j, row in enumerate(rows):
            r = got.get((name, j), {})
            expected = set(WAYS) if device else set(WAYS) - {"wgsl"}
            if set(r) != expected:
                bad.append(f"{name} {row}: expected results from {sorted(expected)}, got {r}")
            ways = [w for w in WAYS if w in r]
            plain = {r[w] for w in ways if w in PLAIN}
            gpu = {r[w] for w in ways if w in GPU and not (agree == "cpu" and w == "wgsl")}
            if show:
                print(f"{name:12} {str(row):28} " + "  ".join(f"{w}={r.get(w, '-')}" for w in WAYS))
            if len(plain) > 1 or len(gpu) > 1:
                bad.append(f"{name} {row}: ways on one side disagree: {r}")
            seen.add("same" if plain == gpu else "split")
        # a split case may agree on some rows (1 + 2 is 3 both ways): split means some row differs
        if (seen != {"same"}) if agree in ("same", "cpu") else ("split" not in seen):
            bad.append(f"{name}: expected {agree}, got {sorted(seen)}" + (" (now the same: update this case)" if agree == "split" else ""))
    for b in bad:
        print("FAIL", b)
    ways = sorted({w for r in got.values() for w in r}, key=WAYS.index)
    print(f"conformance: {len(CASES)} cases, ways {' '.join(ways)}: " + ("ok" if not bad else f"{len(bad)} failed"))
    return not bad


if __name__ == "__main__":
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    sys.exit(0 if main(Path(args[0]).resolve() if args else ROOT / "build" / "wika", "--show" in sys.argv) else 1)
