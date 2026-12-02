import "commands.fut" as c

test "overlapping GPU dispatch uses compiled batches" {
  var r = c.fut(["-v"], c.ROOT + "/tests/gpu_ordered.fut")
  var batches = 0
  var faults = 0
  for line in c.lines(r.err) {
    if line.has("ran ordered batches over overlapping storage") { batches += 1 }
    if line.has("ordered batch stopped at a storage bounds error") { faults += 1 }
  }
  expect r.code == 0 && batches == 13 && faults == 2
}
