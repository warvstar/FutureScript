// what tests/cli stands on: futPath() (fut again), programPath() (files beside a test), environment()
import "cli.fut" as cli

test "futPath runs fut again; programPath is this file; environment is the whole of it" {
  var r = exec([futPath(), "explain", "hot-alloc"])
  expect r.code == 0 && r.out.slice(0, 10) == "hot-alloc:"
  var p = programPath()
  expect p.slice(0, 1) == "/" && p.slice(len(p) - 17, len(p)) == "builtins_test.fut" && cli.exists(cli.program("perf.fut"))
  var e = environment()
  expect e.HOME == env("HOME") && e.PATH == env("PATH")
  expect cli.fut([cli.program("probe.fut")], {env: {FUT_CLI_PROBE: "yes"}}).out == "yes\n"
}
