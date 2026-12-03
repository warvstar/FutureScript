import "commands.fut" as c

test "GPU dispatch preserves lane order in compiled batches" {
  var r = c.fut(["-v"], c.ROOT + "/tests/gpu_ordered.fut")
  var batches = 0
  var faults = 0
  var invalidElements = 0
  for line in c.lines(r.err) {
    if line.has("ran ordered GPU batches") { batches += 1 }
    if line.has("ordered batch stopped at a bounds error") { faults += 1 }
    if line.has("ordered batch stopped at an invalid storage element") { invalidElements += 1 }
  }
  expect r.code == 0 && batches == 29 && faults == 12 && invalidElements == 1
  expect r.err.has("compiled floatPairs (ordered dispatch)")
  expect r.err.has("compiled shadePair (ordered dispatch)") && r.err.has("compiled shadeFloatWords (ordered dispatch)")
  expect r.err.has("compiled shiftComponents (ordered dispatch)") && r.err.has("compiled writeMatrixComponents (ordered dispatch)")
  expect r.err.has("compiled shiftUniform (ordered dispatch)") && r.err.has("compiled scatterUniform (ordered dispatch)")
  expect r.err.has("compiled copyUniformBits (ordered dispatch)")
  expect r.err.has("compiled parameterWords (dispatch)") && r.err.has("compiled replaceParameter (dispatch)")
}

test "GPU map preserves NaN bits and commits complete batches" {
  var r = c.fut(["-v"], c.ROOT + "/tests/gpu_map.fut")
  var ranges = 0
  for line in c.lines(r.err) {
    if line.has("ran compiled map batches") { ranges += 1 }
  }
  expect r.code == 0 && ranges >= 5
  expect r.err.has("ran compiled map batches for converge") && r.err.has("ran compiled map batches for loopPick")
  expect r.err.has("ran raw map batches for negate") && r.err.has("ran raw map batches for mapWords")
}

test "CPU draw compiles float attachments with exact bits" {
  var r = c.fut(["-v"], c.ROOT + "/tests/gpu_draw_bits.fut")
  expect r.code == 0 && r.err.has("drew with compiled paintBits") && r.err.has("drew with compiled pureBits")
  expect r.err.has("drew with raw float entry for passFlat")
}

test "ordered CPU profiling matches the evaluator's source counts" {
  var r = c.fut(["-v"], c.ROOT + "/tests/gpu_profile_ordered.fut")
  var profiles = 0
  for line in c.lines(r.err) { if line.has("profiled ordered GPU batches") { profiles += 1 } }
  expect r.code == 0 && r.out == "true\ntrue\n" && profiles == 2
}
