// host_test.fut's: processes and signals, bytes to exec and to files, in the directory args()[0]
var d = args()[0]
writeFile(d + "/bin", u8s([0, 1, 255]))
print(u8s(readFile(d + "/bin")), exec({cmd: ["wc", "-c"], input: u8s([1, 0, 2])}).out.trim())
print(exec({cmd: ["/bin/sh", "-c", "echo $A.$HOME"], env: {A: "x"}}).out)
var pid = startProcess({cmd: ["/bin/sh", "-c", "echo one; sleep 0.3; echo two >&2; sleep 0.3; printf three"]})
var seen = []
while true {
  var o = readOutput(pid)
  if o == nil { break }
  seen.push(o)
}
print(seen, waitProcess(pid))
var g = startProcess({cmd: ["/bin/sh", "-c", "sleep 30 & sleep 30"], group: true})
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
try { waitSignal(["SIGKILL"]) } catch e { print(e) }
try { startProcess([d + "/nope"]) } catch e { print(e) }
// a piped stdin: writeInput as the process runs, closeInput for its end; a write once it has gone is false, not fatal
var cat = startProcess({cmd: ["cat"], pipeInput: true})
print(writeInput(cat, "hi "), readOutput(cat).out)
writeInput(cat, u8s([111, 107]))
print(closeInput(cat), closeInput(cat), writeInput(cat, "late"))
var rest = ""
while true {
  var o = readOutput(cat)
  if o == nil { break }
  rest += o.out
}
print(rest, waitProcess(cat))
var gone = startProcess({cmd: ["/bin/sh", "-c", "exit 0"], pipeInput: true})
waitProcess(gone)
print(writeInput(gone, "x"))
try { startProcess({cmd: ["cat"], pipeInput: true, input: "x"}) } catch e { print(e) }
try { exec({cmd: ["cat"], pipeInput: true}) } catch e { print(e) }
