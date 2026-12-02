// fut --profile with std/gpu (natively, with its library: python3 build.py gpu): each frame's uploads, readbacks,
// dispatches and submits; parity checks and where buffers go; each pass's GPU time where the device has
// timestamp-query, and --gpu-ablate
import "cli.fut" as cli

fn prog(name: str): str { return cli.program("gpu/" + name) }

// fut --profile out args... file: {r, recs}
fn profile(d: str, name: str, args: list): map {
  var out = "{d}/{name}.prof"
  var r = cli.fut(["--profile", out] + args)
  var recs = []
  for l in cli.lines(readFile(out) ?? "") { recs.push(parseJson(l)) }
  return {r: r, recs: recs, out: out}
}
fn ofType(recs: list, t: str): list {
  var out = []
  for x in recs { if x.type == t { out.push(x) } }
  return out
}

test "fut --profile with std/gpu: each frame's uploads, readbacks, dispatches and submits" {
  var d = cli.scratch("gpu_counters")
  var p = profile(d, "g", ["--pass", "wall", prog("counters.fut")])
  var frames = []
  for x in ofType(p.recs, "frame") {
    var g = {}
    for k in x.counters ?? {} { if cli.startsWith(k, "gpu.") && !cli.endsWith(k, "Us") && k != "gpu.passes" { g[k] = x.counters[k] } }
    frames.push(g)
  }
  var want = {"gpu.uploads": 2, "gpu.uploadBytes": 4004, "gpu.readbacks": 1, "gpu.readBytes": 4000, "gpu.dispatches": 1, "gpu.submits": 2,
              "gpu.buffers": 1, "gpu.buffersRead": 1}
  expect p.r.code == 0 && len(frames) == 3 && p.recs[0].counters["gpu.readbacks"] == 3
  expect frames[1] == want
  expect frames[2] == want
  cli.removeTree(d)
}

test "std/gpu's parity checks, in the profile and fut map --gpu; where its buffers go" {
  var d = cli.scratch("gpu_parity")
  var p = profile(d, "p", [prog("parity.fut")])
  var twice = parseJson(p.r.out == "" ? "\{}" : p.r.out).twice ?? {}
  expect p.r.code == 0 && twice.checks == 2 && twice.elements == 512 && twice.differ == 0 && len(ofType(p.recs, "parity")) == 2
  expect cli.fut(["map", "--gpu", "--profile", p.out, prog("parity.fut")]).out.has("the same bits on the profiled GPU (512 values checked)")
  var b = profile(d, "b", [prog("buffers.fut")])
  var bufs = {}
  for x in ofType(b.recs, "buffer") {
    var parts = x.site.split("/")
    bufs[parts[len(parts) - 1]] = x
  }
  var k = bufs["buffers.fut:4"] ?? {}
  var s = bufs["buffers.fut:5"] ?? {}
  expect b.r.code == 0 && b.r.out == "8\n" && k.dispatches == 3 && k.cpuReads == 1 && k.cpuWrites == 1
  expect s.cpuWrites == 4 && s.cpuWriteBytes == 1024 && s.dispatches == 0 && bufs["buffers.fut:7"] != nil
  var m = cli.fut(["map", "--json", "--profile", b.out, prog("buffers.fut")]).out
  expect m.has("buffers.fut:4\",\"flow\":\"read back\"") && m.has("buffers.fut:7\",\"flow\":\"stays on the GPU\"")
  cli.removeTree(d)
}

test "each pass's GPU time by its gpu fn, and each frame's (where the device has timestamp-query); --gpu-ablate takes the GPU less time" {
  var d = cli.scratch("gpu_passes")
  var p = profile(d, "p", [prog("passes.fut")])
  var dev = ofType(p.recs, "gpuDevice")
  expect p.r.code == 0
  if len(dev) == 0 { return }  // (no timestamp-query on this device)
  var pass = ofType(p.recs, "gpuPass")[0] ?? {}
  var frames = ofType(p.recs, "gpuFrames")[0] ?? {}
  expect dev[0].quantized == false && pass.name == "twice" && pass.passes == 20 && pass.ms > 0 && frames.n == 20
  var a = profile(d, "a", ["--gpu-ablate", "fragment,quarter", prog("ablate.fut")])
  var ablated = {}
  for x in ofType(a.recs, "gpuAblation") { ablated[x.mode] = x }
  expect a.r.code == 0
  for m in ["fragment", "quarter"] {
    var g = ablated[m]?.gpuP50 ?? [0, 0]
    expect g[1] >= 0 && g[1] < g[0]
  }
  cli.removeTree(d)
}
