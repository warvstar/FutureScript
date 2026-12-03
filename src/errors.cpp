// Error codes: every compile and runtime error the compiler or runtime raises names the rule it broke with a stable
// code, shown after the message ("undefined name 'x' [undefined-name]") and as "code" in --json records. A code is
// never renamed or reused; `wika explain code` prints its rule and fix. The format string of an error states its
// code with a leading "@code " (fail("@syntax expected '%c'", c), ERR("@index index %s out of range")), which
// takeCode strips. tests/specs/codes.wika raises each code at least once.
#include "wika.h"
#include <cstring>

namespace {
struct ErrCode { const char *code, *rule, *fix; };
const ErrCode codes[] = {
    // compile time
    {"syntax", "The source doesn't parse.", "Read the caret: it points where the parser expected something else."},
    {"undefined-name", "A name is used that nothing defines where it is used.", "Define it, import the file or package that does, or fix the spelling."},
    {"private", "A name private to a file is used from another file (or in a pub contract).", "Mark it pub where it is declared, or don't use it here."},
    {"not-in-interface", "A name is pub inside a package but not part of the package's interface.", "Make it pub in the root file, or re-export its file there with pub import."},
    {"not-a-value", "A module or an effect is used as a value.", "Use one of its members: m.name, or Effect.op(...)."},
    {"arity", "A call passes a different number of arguments than the function, operation or handler takes.", "Pass exactly the declared parameters."},
    {"unknown-type", "A type annotation names no type.", "Use num, str, bool, list, map, fn, any, a class, a type declared with type, A | B, a literal (\"GET\", 3, true, nil), a {shape}, list<T>, map<K, V>, or T?."},
    {"unknown-effect", "An effect name or a handled operation isn't one.", "Use io, clock, random, yield, a declared effect, or one of its operations."},
    {"misplaced", "A construct is used where it isn't allowed (self outside a method, break outside a loop, a nested named fn, ...).", "Move it where the message says it belongs."},
    {"duplicate", "A name is declared twice in one scope.", "Rename or remove one of them."},
    {"class", "A class declaration breaks a rule (its superclass, field defaults, init).", "Follow the message: use scalar literals, [] or {} for fields; set other values in init."},
    {"override", "A method replaces an inherited one without override, or override replaces nothing, or changes its parameters, types or effects.", "Write override exactly when replacing, and keep the replaced method's signature."},
    {"import", "An import can't be resolved, crosses a package boundary, or forms a cycle.", "Import files by path inside a package and packages by name (with a dep line in wika.pkg)."},
    {"manifest", "A wika.pkg line is malformed.", "Fix the line: name, version, root, dep, js, wasm or c."},
    {"extern", "An extern declaration can't bind: an unknown module, function, library or parameter type.", "List the module in wika.pkg for this build, and use the types the message names."},
    {"gpu", "A gpu fn uses something the GPU doesn't have (strings, lists, maps, globals, recursion, an untyped parameter, ...), or a gpu var is assigned.", "Use num, u32, bool, vector, matrix and struct values, locals, parameters and gpu vars, and call only gpu fns, sqrt, floor, int, vector and matrix constructors, unpack4x8unorm, f32Bits, f32FromBits, countOneBits, countLeadingZeros and std/math; match only on a u32 or i32; an entry point (gpu vertex fn, gpu fragment fn, gpu compute(64) fn) takes and returns its stage's values, and groups of resources (type G = {u: uniform<T>, s: storage<list<T>>})."},
    {"gpu-uniformity", "A barrier, subgroup op, derivative or implicit-LOD texture sample runs under control flow that varies across invocations, or a uniform<T> parameter or var is given a value that varies. The GPU needs every invocation of a workgroup, subgroup or quad to reach these together.", "Make the condition depend only on uniform values (parameters marked uniform<T>, gpu vars, uniform buffers, read-only storage at uniform indices), or move the barrier, subgroup op or derivative out of the branch and select its result after; for a texture, sample with an explicit level or gradient (textureSampleLevel, textureSampleGrad)."},
    {"gpu-gather", "Warning: a load or store indexes memory with a value that varies across invocations. On the CPU a gang turns it into one access per lane instead of one wide load, and on the GPU it can scatter across cache lines.", "Keep the index uniform where the algorithm allows, index by the invocation's own id so neighbours touch neighbouring memory, or lay the table out by lane."},
    {"gpu-divergence", "Warning: a branch or loop condition varies across invocations, so a gang (and a GPU subgroup) runs both arms, or keeps looping until its slowest lane is done, with the other lanes masked off.", "Hoist work that doesn't depend on the condition out of the branch, make heavy arms cheap, sort the work so neighbouring invocations take the same path, or bound the loop by a uniform count."},
    {"gpu-serial", "Note: a compute entry whose workgroup is wider than a gang uses barriers or subgroup ops, so the CPU runs its invocations in turn between barriers instead of in SIMD lanes.", "Fine if the GPU is the target. For the CPU, use a workgroup of 64 or less, or split the work so the barrier isn't needed."},
    {"gpu-cpu", "Note: this GPU function uses the CPU evaluator because its body or signature is outside the shared optimizing backend's GPU subset.", "See the compiled GPU calls and dispatch section of docs/typing.md for the supported forms."},
    {"gpu-emulated", "Note: a feature here is emulated where the device lacks it (subgroups through workgroup memory and barriers, 64-bit numbers as pairs of u32), which costs more than the native op.", "Fine where the device has the feature; where it doesn't, keep the emulated op out of hot loops."},
    {"gpu-num", "Note: in a gpu fn, num is f32 (WGSL has no f64): the word means something else there than in plain code, where num is f64.", "Write f32. wika check --fix file.wika renames each num a gpu fn reads, in its signature, body, gpu vars and the types it uses."},
    {"gpu-wide", "Warning: 64-bit integer arithmetic (u64, i64) is emulated with u32 pairs on the GPU; multiply is four multiplies and carries, divide and remainder are a 64-step loop.", "Keep hot arithmetic in u32 or i32; divide by powers of two with shifts and masks."},
    {"gpu-contention", "Warning: every invocation does an atomic on the same storage address, so they queue behind one another.", "Combine within the subgroup first (subgroupAdd, then one atomic from subgroupElect()), or use workgroup memory and one atomic per workgroup; std/mesh's keep does this for appends."},
    {"slow-untyped", "Note (an error in a fast fn): in a function whose signature has a type, a parameter or var has no type, nor does its value, so code using it checks what it holds.", "Give it a type (x: num, xs: f32s, b: Body), or leave it: speculation may still make the code fast."},
    {"slow-check", "Note (an error in a fast fn): a store to a number-typed var in a loop is checked each time round, because the value's type isn't known there.", "Type what the value comes from (a parameter, a list<num>, a field), so the check goes."},
    {"slow-call", "Note (an error in a fast fn): in a loop, a call of a value, or a method of a value whose type isn't known, is found when it runs.", "Call a named fn, or give the receiver a type (b: Body) so the method is known."},
    {"slow-alloc", "Note (an error in a fast fn): in a loop, a list or map literal, a closure or an interpolated string allocates each time round.", "Make it once before the loop and reuse it, or write into a buffer."},
    {"slow-scalar", "Note (an error in a fast fn): a store in a range loop indexes a typed floating-point buffer with a different expression than the loop counter.", "Index the buffer with the loop counter so SIMD lanes address distinct elements."},
    // wika perf: what hot code does that it shouldn't (warnings, from a profiled run)
    {"hot-alloc", "Warning: hot code allocates here, many times, and the optimizing tier doesn't remove it. Each object costs the allocation, and a collection later; an object nothing keeps is pure waste, and one that is kept grows the heap.", "Reuse an object or a buffer made once outside the loop (clear it, overwrite its fields), use numbers or vectors in place of small lists, return several results in an object the caller owns, or keep the object from escaping (a local instance whose fields are only read and written there costs nothing once the function is optimized). expect allocs { ... } == 0 in a test keeps it fixed."},
    {"hot-generic", "Warning: optimized code does arithmetic or a comparison here on values it can't assume are numbers (it saw other types there), so each one is a call into the runtime instead of an instruction.", "Keep the values numbers: don't mix strings, nil or lists into a variable or field that holds numbers, convert once (num(x)) where they come in, or give the variable a type (var x: num)."},
    {"hot-deopt", "Warning: the optimized code assumed something here (a type, a class, a shape) that kept turning out false, so it went back to slower code and was compiled again, maybe with less speculation.", "Make the values at that line the same kind every time: one class for objects that meet there, numbers or vectors but not both, fields set in init and not added later."},
    {"hot-unoptimized", "Warning: a hot function isn't compiled by the optimizing tier (the message gives the construct it can't compile yet), so it runs in slower code.", "Move the construct the message names out of the hot function into one called rarely, or restructure it; otherwise the function runs as it is, slower."},
    {"limit", "A fixed limit is exceeded (parameters, fields, effects).", "Pass a map or list instead of more parameters; split the class or effect."},
    // compile time or run time
    {"mix", "An operator meets numbers of two known types that differ (a u32 and an i32, a u32 and a num), or a u32 or i32 meets a number that isn't whole.", "Convert one side: u32(x) and i32(x) truncate a num (and wrap a whole number); num(x) makes a num of a u32 or i32."},
    {"nil", "A local or parameter declared T? (it may be nil) is used as a T (a field, a method, an index, an operator, or passed or stored where a T is declared) where no check of it has ruled nil out.", "Check it first (if x != nil { ... }, or if x == nil { return }), give a default (x ?? d), use x?.f, or declare it T if it is never nil."},
    {"type", "A value doesn't have the declared type of a parameter, result, field or var.", "Pass or store a value of that type, or change the declaration (T? allows nil)."},
    {"atomic", "Something that can't be undone (io, yield) happens inside atomic { }.", "Do it after the block, or handle the io inside the block."},
    {"effect", "A function performs or calls something its declared effects don't allow (a compile error where the operation or the declaring fn is called directly; otherwise when it runs).", "Add the effect to the declaration (and its callers'), or handle it. `wika map --effects file.wika` shows what each function does."},
    {"unhandled", "An operation of a declared effect is performed with no handler for it.", "Wrap the call in handle { } with Effect.op(...) { }."},
    {"match", "A match leaves out variants of its enum with no else arm, its value is not one of the enum's variants, or a range arm (a..b) holds no number.", "Add an arm for each variant the message lists (or else { }), and match only values of that enum."},
    {"no-field", "A field is read or written that the object doesn't have (or, in a closed class, didn't declare). A compile error where the type is known: x: C, or a local var x = C(...).", "Declare it in the class (var name) or the shape, or fix the spelling."},
    // run time
    {"compare", "== or != against a list or map literal: == on lists and maps compares identity, and a literal is a new one, so the result never changes.", "Test emptiness with len(x) == 0. In a test, give the comparison its own expect (or its own part of an expect's && chain): there == compares contents."},
    {"operand", "An operator got operand types it doesn't take.", "Convert first: str(x) for text, int(x) for whole numbers; check for nil."},
    {"no-method", "A method is called that the value doesn't have. A compile error on a list or str whose type is known (a literal, var out = [], xs: list).", "Check the value's type; list, map, str and fiber have a fixed set of methods (the error names the wika spelling, such as lists.contains(l, v) for l.has(v))."},
    {"index", "An index is out of range or not a whole number, or the value can't be indexed.", "Check 0 <= i < len first; pop() needs a non-empty list."},
    {"not-iterable", "for-in over a value that can't be iterated.", "Iterate a list, map, str, range (a..b) or fiber."},
    {"not-callable", "A call of something that isn't a function.", "Check the value; a map key must hold a function to be called."},
    {"budget", "Code running under budget(n, f) took more than n steps (loop iterations and calls).", "Give it a bigger budget, or make it do less: the count is the same on every platform."},
    {"stack-overflow", "Calls nested too deep, usually unbounded recursion.", "Add the base case, or turn the recursion into a loop."},
    {"stale-call", "Old code still running called a function whose parameters a hot reload changed.", "Nothing to fix in the source: let the old frame finish or restart."},
    {"fiber", "A fiber was used wrongly: resumed when finished or running, yield outside one.", "Check f.done() before resuming; yield only inside a fiber's function."},
    {"argument", "A builtin got an argument it doesn't take.", "Pass what the message lists."},
    {"requires", "A caller broke a function's requires clause: the caller's fault.", "Make the call satisfy the clause, or check it before calling."},
    {"ensures", "A function broke its own ensures clause: the implementation's fault.", "Fix the function's body so the clause holds on every return."},
    {"invariant", "A class invariant failed after a call or a field store.", "Fix the method or store that left the object inconsistent."},
    {"expect", "An expect failed.", "The message shows both sides; fix the code or the expectation."},
    {"send", "A value can't be sent to another isolate (a fiber, a js value, a native function, or nested too deep).", "Send plain data: numbers, strings, lists, maps, instances of compiled classes."},
    {"channel", "A channel was used after it was closed.", "Stop receiving once recv() reports the end; close a channel once."},
    {"parallel", "A parallel for's body did something that would make its result depend on which isolate ran which iteration: assigned a variable from outside it, changed a value from outside it, reached a buffer it writes at an index other than its own, or performed an effect.", "Write each iteration's result to a buffer at [i], and combine the results after the loop."},
    {"frozen", "A frozen value (freeze() made it) was changed, or freeze() was given something it can't copy: a channel, task, fiber or js value, a value that contains itself, or one nested too deep.", "Change a copy: thaw(v) gives one you may change. Freeze plain data without cycles."},
    {"spawn", "spawn was given something it can't run, or the build can't run isolates.", "spawn a wika function, or one of the host builtins that run in the background (fetch, fetchAll, exec, execAll, sleep, readLine, readOutput, waitProcess, waitSignal, httpAccept, fileChanges)."},
    {"cancelled", "The task was cancelled (t.cancel()): join() has no result to give.", "Don't join a task you cancelled, or check done() and keep track of which you cancelled."},
    {"isolate", "This isolate was stopped because the isolate that started it ended with an error.", "Fix the error the other isolate reported."},
    {"replay", "A run under wika --replay asked for something other than what the recorded run did at that point, or printed something else.", "The program changed since the recording, or did something the log can't repeat (isolates' timing): record it again."},
    {"js", "A value can't cross to or from JavaScript, or JavaScript threw.", "Pass plain data (numbers, strings, lists, maps with string keys); catch the JS error with try."},
    {"host", "The host couldn't do it: no display, a file that can't be written, a process that can't start.", "Check the environment the message names."},
    {"memory", "Out of memory.", "Allocate less, or free references to what's no longer needed."},
};
const ErrCode* find(std::string_view c) {
  for (auto& k : codes) if (c == k.code) return &k;
  return nullptr;
}
// The messages of the last runtime errors raised, with their codes: an error is a string value like any other, so its
// code is found again by that value (and its text, in case the string was collected and its address reused).
struct Raised { V v = NIL; std::string text; const char* code = nullptr; };
TLS Raised raised[16];
TLS unsigned nraised;
}  // namespace

const char* takeCode(const char*& fmt) {
  if (!fmt || fmt[0] != '@') return nullptr;
  const char* e = strchr(fmt, ' ');
  if (!e) return nullptr;
  const ErrCode* k = find(std::string_view(fmt + 1, size_t(e - fmt - 1)));
  if (!k) return nullptr;
  fmt = e + 1;
  return k->code;
}
void noteRaised(V v, const std::string& text, const char* code) { raised[nraised++ % 16] = {v, text, code}; }
const char* raisedCode(V v) {
  for (auto& r : raised)
    if (r.code && r.v == v && is(v, K::Str) && as<Str>(v)->sv() == r.text) return r.code;
  return nullptr;
}
std::string errorLine(V v) {
  std::string s = toStr(v);
  if (const char* c = raisedCode(v)) s += " [" + std::string(c) + "]";
  return s;
}
std::string splitCode(std::string& line) {
  size_t e = line.size();
  if (e < 4 || line[e - 1] != ']') return "";
  size_t b = line.rfind(" [");
  if (b == std::string::npos || !find(std::string_view(line).substr(b + 2, e - b - 3))) return "";
  std::string c = line.substr(b + 2, e - b - 3);
  return line.resize(b), c;
}
std::string errorExplanation(std::string_view code) {
  const ErrCode* k = find(code);
  return k ? std::string(k->rule) + "\n\nFix: " + k->fix : "";
}
const char* codeRule(std::string_view code) { const ErrCode* k = find(code); return k ? k->rule : ""; }
const char* codeFix(std::string_view code) { const ErrCode* k = find(code); return k ? k->fix : ""; }
int explain(const char* code) {
  if (!code) {
    for (auto& k : codes) printf("%-17s %s\n", k.code, k.rule);
    return 0;
  }
  const ErrCode* k = find(code);
  if (!k) return fprintf(stderr, "no error code '%s' (wika explain lists them)\n", code), 1;
  printf("%s: %s\nfix: %s\n", k->code, k->rule, k->fix);
  return 0;
}
