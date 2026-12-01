import "runs.fut" as runs

fn lines(recs) {
  var out = []
  for r in recs { out.push(json(r)) }
  return out.join("\n") + "\n"
}

test "samples runs merged: counts summed by function, line and stack, frames the first run's" {
  var a = lines([
    {type: "profile", pass: "samples", seconds: 0.1, samples: 100, outside: 4, state: "s1"},
    {type: "fn", file: "/a.fut", name: "f", line: 1, "self": 60, total: 90},
    {type: "stack", stack: "<top>;f", n: 60},
    {type: "frames", n: 3}
  ])
  var b = lines([
    {type: "profile", pass: "samples", seconds: 0.2, samples: 50, outside: 1, state: "s1"},
    {type: "fn", file: "/a.fut", name: "f", line: 1, "self": 20, total: 40},
    {type: "fn", file: "/a.fut", name: "g", line: 5, "self": 5, total: 5},
    {type: "frames", n: 7}
  ])
  var recs = []
  for l in runs.mergeSamples([a, b]).split("\n") { if l != "" { recs.push(parseJson(l)) } }
  expect recs[0].type == "profile" && recs[0].samples == 150 && recs[0].outside == 5 && recs[0].runs == 2
  expect recs[0].seconds == 0.3 && recs[0].state == "s1"
  expect recs[1].name == "f" && recs[1]["self"] == 80 && recs[1].total == 130 && recs[1].line == 1
  expect recs[2].stack == "<top>;f" && recs[2].n == 60 && recs[3].name == "g"
  expect len(recs) == 5 && recs[4].type == "frames" && recs[4].n == 3
}
