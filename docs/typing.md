# Typing: one meaning per type, fast where typed

Status (Dec 2026): decisions 1-4 below are accepted. The implementation status is in Progress below.
Goal: types stay optional, and where they are written they give
machine code with no boxes, no speculation and no checks inside, with the same meaning in a plain fn and a gpu fn.
This reverses two non-goals of `docs/optimizing-tier.md` ("Integer types in the language", and escape analysis for
the one case of immutable values); update that file when step 3 lands.

## Starting point (Dec 2026)

- **Annotations cost; they don't pay.** Only `num` speeds anything up. Every other type is a C call to `rt_typechk`
  on each check (`gen_a64.h:534-538`, `types.cpp:310-313`). A `var k: u32` gets an x-register home where a `num` gets
  a d-register (`compile.cpp:2512`), so k is not even known to be a number, and each store calls the helper. A typed
  field that isn't `num` loses the inline-cached store (`rt.cpp:691`). `fn f(a: num): num` keeps its result check in
  optimized code although the value is known NUM (`gen_ir.h:303`).
- **The optimizer's types are ANY and NUM** (`ir.h:22`). NUM comes from parser proofs, feedback guards and entry
  guards; `TYPECHK` is opaque to every pass. Buffer loops get fast from feedback (`bufSite`, `gen_ir.h:671-700`),
  never from `xs: f32s`. Wasm has neither deopt feedback nor buffer speculation, so a declared type is the only way
  wasm can get typed code (wasm nbody is 20× C).
- **`& | ^ << >> %` are never inline**, in any tier: always `rt_binop` (`gen_a64.h:233`, `rt.cpp:547`), 64-bit
  integers in doubles. Hashes, bit sets and pixel packing pay a C call per operator.
- **Two meanings per type:**

  | | plain fn | gpu fn |
  |---|---|---|
  | `num` | f64 | f32 (`wgsl.cpp:298`) |
  | `u32` `*` past 2^32 | raises `[type]` at the store | wraps |
  | `u32` `-` and `/` | f64 | computed in f32 (`wgsl.cpp:843`): `0 - 1` clamps to 0, exact only below 2^24 |
  | `u64` | a double, exact to 2^53 | exact (two words) |
  | `vec3f` | a shared, mutable heap f32s | a value, copied |
  | `var x = 0`, `for i in 0..n` | num | f32, even when n is a u32 (`wgsl.cpp:542, 578`) |

  std already works around one of these: `std/rays/build.wika:18` defines `minus(a, b)` because "a u32's - gives an
  f32".
- **gpu fns never run as machine code.** A single call is a tree-walking interpreter over `gpu::Unit` (`Run`,
  `gpu_eval.cpp:240-1430`) behind a mutex lookup, argument conversion and a heap result; `gpuDispatch` uses a
  64-lane bytecode (`gpu_vec.h`). gpu fns are parsed twice: once by the plain compiler to check names (the body it
  compiles never runs), once by `Tr` (`wgsl.cpp`) into the typed Unit. The two share only the lexer and symbols.
- **Vectors are heap f32s.** `a + b * 2` on vec3fs is two helper calls, two handles and four mallocs
  (`elementwise`, `rt.cpp:1213`); swizzles re-parse the field name per read and never cache (`rt.cpp:1275`).
- **SIMD:** x86_64 only (`vectorize`, `opt_passes.h:873`), double lanes even for f32s, from feedback, no
  reductions. None on arm64 or wasm.
- **No diagnostics for plain code.** The note channel exists (`CState::warn`, `compile.cpp:54`) and only gpu fns
  feed it.

## The rules

The principles: types are optional; one meaning per type; annotate boundaries, infer the rest; checked at the
boundary, trusted inside; slow paths are visible. Made precise:

- **Types.** `num` (f64), `f32`, `f16`, `u32` `i32` `u64` `i64`, `bool`, `vec2f..vec4f`, `vec2h..vec4h`,
  `mat2x2f..mat4x4f`, buffers, and today's `str list map fn any`, classes, shapes, unions.
- **Inference.** Parameters and results carry types. A local takes its initializer's type. A literal takes the type
  of what it meets (`k & 15` is a u32 because k is). A `for` counter takes its bounds' type. A literal with nothing
  to meet is `num`, and in a gpu fn, where WGSL has no f64, `f32`.
- **Operators don't mix known types; boundaries convert.**
  - Two numeric operands whose types are known and differ: compile error `[mix]`, whose fix names the conversion
    (`f32(n) * x`, `k + u32(i)`). WGSL has the same rule, so gpu fn authors already know it.
  - A literal adapts at compile time (`1.5` meeting a u32 is an error). An untyped operand adapts when it runs,
    checked like a boundary; a str under `+` still concatenates.
  - At a boundary (argument, return, typed var or field, buffer element, `list<T>`) a value of another type converts:
    to an integer type it must be whole and in range, else `[type]` (today's check, kept); to f32 or f16 it rounds.
    A num going into an integer place converts when it runs, if whole (Julia's rule: `var n: num = 6` passes to a u32
    parameter; 2.5 raises). An f32, or a literal that isn't whole, going into one is a compile error: write `u32(x)`,
    so truncation is always visible. (Go, Rust and Swift make a num there an error too; it would flag every num
    counter that reaches a u32, for no truncation it prevents.)
  - Inside a list, map or shape (Julia's and Dart's rule, not a deep copy): a literal written where the type is
    converts in place, since nothing else holds it yet (a call's argument, a typed var's value, a typed fn's result:
    `sum([1, 2])`, `var ks: list<u64> = [2 ** 63, 18446744073709551615]`); a list or map that keeps its type converts
    what is stored into it; anything else is checked, not converted, since other code may hold it: a number in a
    `list<u64>` raises, naming the fix (write the literal there, or `lists.map(xs, u64)`). An f32 inside one may be
    any number (f32 arithmetic rounds it when it meets it, as a gpu fn's storage reads it).
  - `num(x) f32(x) f16(x) u32(x) i32(x) u64(x) i64(x)` convert as WGSL does: float to integer truncates toward zero
    and saturates; integer to integer wraps.
- **Arithmetic.** Integer `+ - *` wrap, `/` truncates toward zero, `%` floored as wika's, shifts mask by the width,
  `x / 0` is x and `x % 0` is 0 (gpu fns' rules today). f32 rounds after every operation; no FMA contraction
  anywhere (same bits on every platform stays true).
- **Untyped places.** A machine value stored where no type is known (a list, a map, an untyped param) is a plain
  number when a number holds it exactly (u32 i32 f32 f16). u64, i64, vectors and matrices keep a kind of their own
  there: an immutable box, `typeOf` `"u64"`, `"vec3f"`.
- **Vectors and matrices are values.** Immutable, no identity, `==` by value. `v.x = e`, `v.xy = e` and `v[i] = e`
  on a variable assign it a new vector, as in gpu fns. `len(v)`, `v[i]` and `for x in v` keep working. A vector is no
  longer an f32s: `f32s(v)` converts.
- **gpu fn = typed fn + WGSL's limits.** The same rules; `Tr` adds only what WGSL rules out (recursion, strings,
  maps, lambdas, globals, dynamic sizes) and the uniformity analysis.

One hazard is inherent: types now change results, so deleting `: u32` can turn wrapping into growth. Inference from
initializers keeps locals typed through refactors, and a value reaching an untyped place is a boundary the notes can
point at (`h loses its u32 type here`).

## What typed code compiles to

A function whose every value has a known machine type compiles with no speculation guards (so no deopt), no helper
calls but the calls it writes, and no allocation but what it builds. Arguments are checked on entry, inline (a few
instructions each; inlining drops the checks of values the caller knows; a second, unchecked entry was planned and
dropped: see Progress). Integers live in general registers, f32/f64 in float registers, vec4f in one q/xmm/v128 register
(vec3f padded). Because vectors are immutable and identity-free, keeping them in registers needs no escape analysis:
where one escapes, it is boxed there.

## Slow paths are visible

`wika check` and the LSP report notes, from functions with at least one annotation only (untyped code stays quiet):

| Code | Says |
|---|---|
| `slow-untyped` | `fillSpan` boxes `z`: it has no type |
| `slow-check` | `z` is checked each time round the loop: an untyped value meets a u32 |
| `slow-call` | a call through a value, or a method on a receiver whose class isn't known |
| `slow-alloc` | allocates each time round the loop (an untyped vector op, a list literal, a closure, interpolation) |
| `slow-scalar` | this loop over typed buffers isn't vectorized, and why (a float reduction, a store not at the counter) |

They state what the compiler can't prove, not what will be slow: speculation may still make the code fast. A
marker turns a function's notes into errors, and then the guarantee above holds. Proposed spelling `fast fn`, not
`hot fn`: "hot" already means a function called often enough to tier up (`HOT = 1000`, `compile.h:285`), and is a
name in `tests/isolates_busy.wika` and `tests/lists_bytes.wika`. Either way it is contextual, as `gpu` is (`gpuFn()`,
`compile.cpp:4062`), so no identifier breaks.

## What unifies, what stays separate

Unify the meaning and the back end; keep two front ends.

- **One module for the numeric rules**: which type two operands meet in, what converts where, wrapping, rounding.
  `compile.cpp` and `Tr` both call it, so the two can't drift apart again.
- **One IR and one set of lowerings.** gpu fns compile through `ir.h` and `lower_*.h` by way of a builder from
  `gpu::Unit` to `ir::Func`. `Run` then goes for single calls, and in time `gpu_vec.h`'s bytecode too, once dispatch
  is the vectorizer running over a gang's lanes: one engine instead of three.
- **One runtime representation** for vectors, matrices and u64s on both sides. No conversion where a gpu fn is
  called, and no special cases such as `vec@set` or `update()` writing a vector in place.
- **One diagnostics path**: gpu notes and slow-path notes share `warn()`, `errors.cpp`'s table and the LSP.
- **One conformance test**: typed expressions run through plain tier 1, the optimizing tier, the gpu path and WGSL
  must give the same bits. It keeps the unification honest.

Separate:

- **The parsers.** The plain compiler has no AST by design. WGSL emission and the uniformity check need a tree.
  `Tr` becomes the checker of WGSL's limits and the WGSL emitter, never a second definition of a type.
- **gpu-only features** (groups, atomics, textures, subgroups, derivatives) stay on the interpreter until the
  builder takes them, each with a note, and only until step 5's deletion milestone.

## Plan

Each step lands alone and pays alone. Steps 1 and 2 change no meaning and show whether typed code gets fast before
anything breaks.

1. **Annotations stop costing.** Inline the scalar and buffer-kind checks as `num`'s is. Typed number locals get
   d-register homes and stay proven. Typed fields keep the cached store. Drop the result check when the value is
   proven. `TYPECHK` becomes a fact the passes read: after one passes, a value is NUM, a class instance of known
   layout, or a buffer of known kind, so `bufSite`'s hoisting works from a declaration without feedback, wasm
   included. Inline `& | ^ << >> %` when both operands are proven whole. Inline `for x in xs` over a typed buffer.
   ~~Add the unchecked entry~~ (dropped: see Progress). Measure: typed variants of the bench kernels (sieve on u8s, a u32 hash, nbody with typed
   fields) in `bench/run.wika`, native and wasm.
2. **Notes and `fast fn`.** `warn()` at the points where the plain compiler picks a slow path, under `editorCheck`
   only (tiering compiles functions again), with std's notes filtered as `checkGpu` does (`compile.cpp:4164`). Codes
   in `errors.cpp`; tests in `tests/specs/codes.wika` and `tests/cli/lsp_test.wika`.
3. **Machine scalars (the breaking step).**
   - First, before any meaning changes: the shared numeric rules module, with `Tr` moved onto it unchanged, and the
     conformance test (typed expressions run four ways: plain tier 1, the optimizing tier, the gpu interpreter, and
     WGSL on a device when one is present; the bits must match). Every later change is then made in one place and
     checked on all four.
   - IR value kinds I32, U32, I64 (u64 shares its ops) and F32, lowered on a64, x64 and wasm.
   - Plain code: wrapping integers, `f32`, the conversions, `[mix]`. u64/i64 get their box.
   - gpu fns: u32 `-` and `/` become integer operations (delete `minus`), counters typed by their bounds, `num`
     becomes `f32`, and implicit f32/u32 mixing becomes `[mix]`.
3.5. **More compile-time errors, with no new annotations (before the IR I64/F32 kinds).** Decided (Dec 2026):
   - Prefer checks that need no annotations; annotations stay optional everywhere. The value is in the checking.
   - Never an error on code that would run correctly (the reason for the float-int rule): where the compiler can't be
     sure, the check when it runs decides, or at most a `wika check` note.
   - No type-level features (rich generics, conditional types): agents struggle with them.
   - Every error names its fix, as `[mix]` does.
   Slices: (1) calls of known fns, constructors and methods: argument count and types where the value's is known, and
   literal arguments take the parameters' types; (2) nil: a `T?` used as a `T` without a check, narrowing after
   `if x != nil`, `if x == nil { return }`, `x ?? d`; (3) exhaustive `match` over enums and unions of literals unless
   there is a default arm; (4) untyped locals' types inferred from literals and known results, for the same checks,
   with no change to what runs; (5) `wika check` reports all of these without running anything, and README and spec
   tell agents to run it before tests.
4. **Vectors and matrices as values.** A new immutable object kind with the components inline (one allocation
   instead of a handle and two mallocs, even in untyped code); an IR vector kind in SIMD registers; swizzles resolved
   at compile time.
5. **gpu fns compiled.** A builder from `gpu::Unit` to `ir::Func` (the Unit is already typed, structured and
   non-recursive with fixed frames) over step 3's and 4's IR kinds. Single calls run compiled. `Run` stays for what
   the builder doesn't take yet (textures, atomics, subgroups, derivatives), with a note saying so. Then dispatch
   compiles a fn over a gang's lanes with the vectorizer, replacing `gpu_vec.h`'s bytecode.
   **Done means deleted:** step 5 ends when `Run` and `Gang` (`gpu_eval.cpp`, about 1,700 lines), `gpu_vec.h`
   (about 730), and the boundary conversions (`argsOf`, `wordsOf`, `valueOf`) are gone, along with `vec@set`,
   `vec@at` and the allocating half of `elementwise` (`rt.cpp`, step 4). Until then each feature the builder doesn't
   take is a listed gap here, and the conformance test runs it on both paths. Without the deletion, unification is
   strictly more code: the payoff is one engine, not a third.
6. **Views and SIMD.**
   - `b.as(u32s, at?, n?)`: another handle on the same `BufData` with its own `p`, `n`, `et` (the handle already
     keeps "its view of it", `wika.h:276`). Little-endian everywhere. `at` must be aligned to the element size.
   - An aliasing audit first, since "two different buffers never share memory" stops being true
     (`docs/x86-64.md:151`): the vectorizer's overlap test, store-to-load forwarding (`opt_passes.h:1480`), a
     `parallel for`'s lending (compare `BufData`, not handles), and sending, which must kill every handle on the
     bytes.
   - Typed lanes: f32s get 8 lanes on AVX2 and 16 on AVX-512 instead of 4 and 8. A NEON port for arm64, simd128 for
     wasm.
   - Reductions: integer ones vectorize, since wrapping addition is associative and the bits are the same. Float
     ones stay in order (determinism); an explicit `f32x8` accumulator is the escape hatch.

## Progress

Step 1, done (optimizing tier, arm64, x86_64 and wasm; `docs/optimizing-tier.md` has the details):
- `& | ^ << >>` inline on raw integers where pass 1 speculates, `%` always (`tests/opt_bits.wika`). An FNV hash loop
  2.2x faster, pixel packing with `%` 7x. `rt_binop` now takes every int64 (it stopped at 9.2e18).
- u32 i32 u64 i64 checks inline, the helper only on a cold way; a checked number type's value is a number after;
  a `num` check of a known number goes (`tests/opt_typed.wika`). nbody 43 -> 31 ms; the other kernels unchanged.
- Fixed on the way: `k op= x` on a typed local skipped the check when x was a number (`var k: u32 ... k += 1` passed
  2^32). The wasm runtime lacked a WASI environ shim (`web/wika.js`), so `node web/run.mjs` failed to link.

- Tier 1 checks u32 and i32 inline too (the helper only where that fails), and every whole-number type is a number
  type there: a d-register home for such a local, a number parameter, a number result.
- Typed fields keep the cached store: a u32 or i32 field's store checks whole and in range inline (bits 34 and 35 of
  the cache's slot), in tier 1 and the optimizing tier, every arch (`tests/opt_fields.wika`). A loop storing a u32
  field 216 -> 49 ms in tier 1, 17 ms optimized (an untyped field: 50 and 37).

- A var declared a buffer (`a: f64s`, every store to it checked) is indexed inline from the declaration alone: no
  feedback needed, so in every pass and on wasm (which has no buffer feedback), the element a number; where the index
  check fails, the generic index on a cold way (`tests/opt_declbuf.wika`). The wasm opt tier gained buffer loads and
  stores. A dot product of two declared f64s on wasm 98 -> 44 ms; native unchanged (feedback already did it).

- `for x in xs`, xs a local or parameter declared a buffer: the next number inline, a number. A sum over an f64s
  native 75 -> 21 ms, wasm 148 -> 37 ms.

- Checks of a buffer type (`a: f64s`) inline in the optimizing tier (kind, element type); of `list<T>` and
  `map<K, V>`, a collection that passed the type before (it keeps it) inline (`C_ETYPE`), others still the helper.
- Typed bench kernels: `bench/<name>_typed.wika`, run as "wika typed" and "wika wasm typed" (`bench/run.wika`). nbody
  typed (num fields and parameters, `list<Body>`) 30 -> 12.6 ms natively, now level with untyped (12.2); on wasm
  14.0 against 12.7, where tier 1 still asks the helper for `list<T>`. mandelbrot typed level. (The findings' "wasm
  nbody 20x C" is stale: it is 1.7x now.)
- Tier 1 makes the same buffer, `list<T>` and `map<K, V>` checks inline (`objCheck`, wika.h), every arch.
- Types no longer make a function too big to inline: its size for inlining (600 characters) leaves out the types
  written in it and its comments. nbody's `advance` with its parameters typed had crossed it, so it was called, not
  inlined, on wasm. nbody typed and untyped are now level natively and on wasm (about 12.3 ms each).
- Seen on the way: nbody with its bodies in f64s, one per component, runs 23 ms against 12 for fields, with or without
  types (index conversions per access; not a typing matter).

- A declared class checked inline in every tier: an instance of the class itself by its `Class` pointer (a reload
  keeps the object, changing it in place), a subclass's instance through the helper. A loop calling
  `area(s: Shape)` 103 -> 47 ms. It is not a fact for field reads: a class doesn't fix an instance's slot count or
  where its slots are, so their header check stays (it leaves loops where pass 1 speculates).

- Whole-number checks fail to pass 2 where pass 1 speculates (no helper call left in a loop; one that keeps failing,
  a u64 past 2^63, gets code without speculating there), and a constant that fits is not checked. A loop calling
  `f(a: u32, b: u32, c: u32, d: u32)` inlined 33 -> 12.5 ms, untyped 11.8.
- Dropped: the unchecked entry. Called, not inlined, four u32 parameters cost about 1.1 ns a call (46 against 35 ms for
  10M calls), and a caller could skip only the checks of what it proves fits: mostly constants (a loop counter's
  bound is rarely known). Inlining, which drops checks of known values, covers the calls where it would matter.

Step 1 is done.

Step 2, done: notes and `fast fn`.
- `wika check` and the LSP note slow paths in a function whose signature has a type (std's only in the file checked):
  `slow-untyped` (a parameter, or a var whose value's type isn't known either), and in a loop `slow-check` (a typed
  var or parameter given a value of unknown type), `slow-call` (a call of a value; a method on a receiver of unknown
  class, `push` and `self` aside), `slow-alloc` (list and map literals, closures, interpolation). A note that hangs on
  a static type waits for `checkClasses()` and is dropped when the type turns out known (`reportSlows()`).
- `fast fn` (contextual, as `gpu`; `pub fast fn` too) makes its notes errors, in every compile, not only check
  (`tests/specs/codes.wika`; the LSP's in `tests/cli/lsp_test.wika`). Lambdas, tests and tiering's recompiles say nothing.
- `slow-scalar` reports typed stores that prevent buffer-loop vectorization. See step 6 below.

Step 3, under way:
- The numeric rules in one place, `src/numeric.h`: the kind two operands meet in, the kind arithmetic is computed in,
  `&`/`|`/`^`/shift kinds, shift counts and which literals fit. `Tr` reads them (no meaning changed: its WGSL and
  every gpu test are as before); the plain compiler will.
- The conformance test, `tests/conformance.py` (in the native test suite): 19 typed expressions, each run five
  ways: tier 1, the optimizing tier, a gpu fn called on the CPU, a gpu compute fn under `gpuDispatch`, and that fn on
  the GPU when `build/libwikagpu.dylib` is built. Each case says whether its ways agree ("same") or plain and gpu
  differ ("split"); within a side they always agree. Today 6 agree and 13 split: plain u32/i32 `+ - * <<` raise where
  gpu fns wrap, `/` raises on a remainder where gpu fns truncate, a u32's `-` in a gpu fn is f32's (16777217 - 1 is
  16777215), and `num` is f64 against f32. Each later slice turns splits into sames and edits the case.
- Plain code: u32 and i32 arithmetic wraps. The compiler knows a value's numeric kind (a declared u32, i32 or num
  local, parameter or global; a literal; the result of an operator on those; `u32(x)` `i32(x)` `num(x)`), and an
  operator with a u32 or i32 side is that type's: `+ - * << >> & | ^` wrap, `/` truncates (x / 0 is x), `%` is
  floored (x % 0 is 0), a shift's count is taken mod 32. An untyped side is checked to be one where it runs; a
  string under `+` still concatenates. Known kinds that differ are `[mix]` (u32 and i32, u32 and num, a literal that
  doesn't fit: `% 4294967296` says the arithmetic wraps already). `u32(x)` and `i32(x)` truncate and saturate a
  number, and wrap a whole one (a u32, an i32, a literal); `num(x)` makes a num. In gpu fn bodies the plain
  compiler leaves the rules to `Tr` (gpu fns' slice is next). Conformance: 14 cases agree, 4 split (u32 `-` and
  the u32 loop, where gpu fns still compute in f32, and `num`'s f64 against f32).
- Tier 1 and wasm take the operators in `rt_binop` (op | `O_U32`/`O_I32`); the optimizing tier inlines `+ - * & | ^
  << >>` on raw integers, then the low 32 bits (IBIN `O_U32`/`O_I32`: uxtw/sxtw, mov32/movsxd, and/extend32_s),
  checking an untyped side's range (`tests/opt_wrap.wika`). An FNV loop 5M rounds: 50 ms, against 150 through the
  helper and 80 before this slice (when it computed `% 4294967296` on inexact doubles, a wrong hash).
- gpu fns: a u32's `-` and `/` and an i32's `/` are integer operations (numeric.h's `arith`; the CPU interpreter, the
  gangs and their compiled form gained u32 `-`), a `for` counter takes its bounds' type (a u32 or i32 if either is,
  else f32: `i += 1u`), and `u32(x)` `i32(x)` `num(x)` convert. `std/rays/build.wika`'s `minus()` is gone. Tests
  that changed meaning: `v / 36` wanted as a num is whole now (`num(v) / 36` for the fraction), and a fragment's
  `width(0) / 8`. Conformance: 16 cases agree; `num` (f64 against f32) is the 2 left.
- gpu fns: a u32 or i32 meeting an f32 is `[mix]`, as in plain code and WGSL ("a u32 and an f32 (num) don't mix:
  convert one"); whole literals, a `?:` of two, and a `for` counter over literal bounds adapt to what they meet. 29
  test lines changed, in gpu_fns.wika and std/gpu/gpu_test.wika (`num(k) * w`, `num(v.instance)`, `u32(k)`);
  std/rays and std/mesh needed none.
- gpu fns: `num` is spelled `f32`. Each `num` a gpu fn reads (its signature, body, `num(x)`, gpu vars, the types it
  uses, shared ones too) is a note, `gpu-num`, and `wika check --fix file.wika` renames them (a token's position from
  the note, so no false matches). It renamed 230 in std, the examples and the tests (std/rays 30, std/mesh 1: their packages'
  interfaces changed, so rays 0.3.0, mesh 0.5.0); the gpu sources inside test strings, the docs and the README by
  hand. In plain code `f32` is a type (a number, as `f16`: rounding at boundaries comes with f32 in plain code) and
  `f32(x)` rounds to the nearest f32. Error messages say f32. Next release: the note becomes an error.
- Plain code: `f32` is a type. A value is rounded to the nearest f32 where an f32 is stored (a typed var, parameter,
  result, class field; each tier's type check rounds in place: fcvt, cvtsd2ss, f32.demote), and an f32's `+ - * / %`
  rounds each side and each step, as gpu fns compute (`%`: `a - b * floor(a / b)`, each step an f32's). An f32 meets
  literals and untyped values (checked to be numbers); a num, u32 or i32 is `[mix]`; `& | ^ << >>` on one is `[mix]`.
  `f32(x)` rounds. Tier 1 and wasm take the operators in `rt_binop` (`O_F32`); the optimizing tier inlines `+ - * /`
  (IR `FROUND`, a constant's folded), `%` through the helper (`tests/opt_f32.wika`). Conformance: 6 f32 cases agree
  across the CPU ways bit for bit; the device's f32 differs where WGSL lets it (it contracted `a * b + c` into an fma,
  and divides to 2.5 ulp), so those cases show the device's values and don't compare them. `num_arith` stays split:
  plain num is f64 by design.
- Not yet for f32: an f32 field's store always takes the helper. A loop of f32 arithmetic is about 3x a num loop optimized (5M rounds
  of `s = s * k + 0.5`: 32 against 11 ms): each rounding is a double-float-double conversion on the dependency chain;
  the IR F32 kind (f32s in single registers, rounding free) removes it.
- The IR F32 kind (a64, x64): `Passes::f32Kinds` computes a chain of an f32's `+ - * /` in singles (fadd s / addss),
  the same bits as each step done in a double and rounded (53 bits hold an f32's + - * / with no double rounding
  error). A value is F32 (a single in its d-register's low 32 bits) when it is an FROUND (of a number: one fcvt), an
  FBIN whose every use rounds it and whose sides are F32 or constants that are f32s, or a phi of those, or a phi every
  use of which rounds it (its other values narrowed as they come in: OSR's entry). An f32 operand the compiler knows by
  its type is an FROUND flagged so (no code anywhere else). Anything else reading an F32 reads an FWIDEN made just
  after it (exact). The 5M-round loop: 28 -> 10.6 ms entered at a call, level with num; 23 -> 14 entered by OSR.
  `WIKA_OPT_NOF32` turns it off. Not yet: wasm (its f32s stay doubles, rounded each step), `%` (the helper), FNEG and
  FSQRT, f32 fields' stores, and buffers' f32 elements (read as doubles).
- Then: wasm has the F32 kind too (f32 locals, f32.add .. f32.div, f32.demote; FWIDEN's NaN made the one NaN): the
  5M-round loop 42 -> 14 ms (num 11), OSR-entered 45 -> 15. FNEG and the new FFLOOR of an F32 are F32 (exact). An
  f32's `%` is inline, `x - y * floor(x / y)` each step rounded (rt.cpp's f32Binop; FFLOOR: frintm, roundsd/roundss,
  f64.floor), in singles: a `%` loop 90 -> 40 ms. An f32 field's store is cached (bit 36 of the slot: tier 1 rounds
  the number inline, a64, x64 and wasm; the optimizing tier an FROUND then SETSLOT, where a site's classes all agree):
  a field-update loop 84 -> 35 ms (a num field's 26). Not yet: FSQRT (`sqrt` gives a num), and buffers' f32 elements
  (read as doubles).
- u32 and i32 counters raw (every arch): since u32/i32 arithmetic wraps, a loop's `i += 1` on an `i32` was a number
  made integer, added, sign-extended and made a number again each time round (fcvtzs/scvtf on the dependency chain),
  and its store checked whole and in range: typed mandelbrot 200 ms against 115 untyped, natively and on wasm.
  `Passes::rangeFolds`: what a u32's or i32's arithmetic gives (FOFI of IBIN O_U32 / O_I32), constants, and phis of
  those are known whole and in range, so C_WHOLE and range checks of them fold; such a phi is kept a raw integer (the
  number made from it where used: INTOF of it folds), and its comparisons with constants are C_ICMP. Where a loop is
  entered from tier 1's frame (OSR) or pass 2 (native re-entry), a local declared u32 or i32 is checked once to be one
  (`typedInts`), so its phi is raw there too. Typed mandelbrot 119 ms natively, 118 on wasm, level; an OSR-entered i32
  counter loop 176 -> 68 ms (untyped 66). Raw constants stay at or above 0 (wasm's constants take a negative one's
  bits for an object's). `WIKA_OPT_NORANGE` turns it off.
- Decided on the way: a local declared without a type and set from a bare literal (`var s = 0`) stays untyped (it
  adapts, checked); only declarations and conversions make kinds, so code that never wrote a u32 is unchanged.
- Plain code: u64 and i64 are exact. Each value is a `Wide` (`wika.h`, `src/wide.cpp`): an immutable box of the 64
  bits, `typeOf` `"u64"` / `"i64"`, shown and `json()`ed as its digits, `==` a number of the same value (and hashed as
  one, so `m[5]` finds `m[u64(5)]`), sent and frozen by value. A number converts where a u64 is stored (a typed var,
  parameter, result, field, a gpu fn's argument), whole and in range, else `[type]`; `rt_typechk` gives the converted
  value (`typeConvert`), which every tier already kept. The arithmetic is gpu fns' (`bin64`): `+ - *` wrap, `/`
  truncates (x / 0 is x), `%` floored for an i64, unsigned for a u64 (x % 0 is 0), shifts mod 64, `-k` and `~k` wrap.
  The compiler knows kinds `Q`/`J` (declarations, `u64(x)`, `i64(x)`, results): a u64 meets u64s, u32s and literals
  (an i64 i64s, i32s), anything else `[mix]`; its operators are `op | O_W64`, in `rt_binop`, where a number on the
  other side converts. A literal meeting a u64 or i64 (a typed var's initializer or store, `return` from a typed fn, a
  right operand, `u64(...)`, a field's default) is exact past 2^53 (`wantWide`); one meeting nothing is a num, as
  before, so `1000000000000000100 == 1e18`-style code is unchanged. `num(k)` rounds, `u32(k)` takes the low word,
  `f32(k)` rounds once. gpu fns take and give them (`wordsOf`, `valueOf`). Conformance: 4 u64/i64 cases, all five ways
  the same bits, the device's too (27 cases). `tests/opt_wide.wika`.
- Decided on the way: an untyped u64 meeting an untyped number raises (`a u64 meets a number under '+'`). Where the
  compiler knows the u64 (`var k: u64`), a literal or untyped number adapts; where it can't, adapting would make `x + 1`
  mean two things, and tier 1 proves an operand of `<` or `&` a number when the other side is one (`proveOperands`),
  which a silent adapt would break. `==` and `-k` work either way. `expect` compares as typed code does.
- u64 and i64 raw in the optimizing tier (every arch): a u64's or i64's `+ - * & | ^ << >>` (`op | O_W64`) is an
  IBIN on the 64 bits (flags 2: `>>` unsigned, a u64's), its result boxed by a HELPER H_WIDE {raw, sign} (`wideOp` in
  gen_ir.h). Each side: a Wide constant or a whole number constant in range is a raw constant; a box's raw value; a
  value typed u64/i64 checked a Wide (C_KIND) and read (WIDEV); anything else checked a whole number (a u64's at or
  above 0). Shift counts are taken mod 64. `Passes::wideBoxes` then keeps phis of boxes of one sign raw (each use of
  one: its raw copy, a check that it is a Wide folded true, or a box made just there: before the user, or at the end of
  a phi's predecessor), and drops boxes nothing uses; OSR's entry and native re-entry check a u64/i64 local once
  (`typedInts`). On wasm a box only REENTER reads is made in its rare call's way. An FNV-64 loop over a string: 177 ->
  47 ms natively (what remains is `s.byte`), 516 -> 99 on wasm; with a constant byte, 7 ms native, 367 -> 17 wasm.
  `WIKA_OPT_NOWIDE` turns it off.
- Then comparisons and `/ %` raw too: a u64's or i64's comparison is a C_ICMP (flags 2: unsigned, a u64's) between
  true and false, which an `if` testing it threads into one branch (`threadBranches` decides a constant's truth now);
  `/` and `%` are H_WDIV on the raw values (a call: no box, and bin64's x / 0, x % 0 and least / -1 the same on every
  arch). A comparison loop 38 -> 8 ms natively, a `/ %` loop 215 -> 8 (tier 1's: no box either way now). And on wasm,
  OSR's entry checked a u64 local to be a number (tier 1 marks its slot as one) and then a Wide, so it failed every
  time and the loop stayed in tier 1: a u64 loop in one long call 72 -> 1.4 ns a step. Not yet: fields, lists and gpu
  buffers of u64 (each a box), and a u64 passed or returned (boxed at the call).
- A literal past 2^53 retains its exact value at a known 64-bit function boundary, including within
  list and shape literals. GPU functions read the same integer token and carry its exact words into WGSL.
  Calls whose parameter types are unknown still need `u64(...)` or `i64(...)` for exact literals. No `u64s` buffer.
- The float-int boundary and what lists, maps and shapes hold (the rules above): a float into an integer place
  converts when it runs if whole; an f32 or a fraction there is a compile error (`intPlace`: a typed var's value or
  store, a typed fn's result; not in gpu fns, whose `var k: u32 = x` truncates as WGSL's conversion does). A list or
  map literal where it meets a type is made `FRESH` (`wika.h`; `rt_list`/`rt_map` take `n | LIT_FRESH`, so no extra
  call), and the compiler gives its items' literals their element or field types (exact u64s). The check
  (`types.cpp`'s `accepts`, `TOP`/`IN`/`LIT`) converts a FRESH one's numbers in place once it passes and clears the
  flag; a store clears it too. Inside anything else a u64 or i64 must be a Wide already. A typed list's or map's store
  converts (`typeWrite` gives the value stored). A literal only marks itself where a type it meets may convert
  (`converts`), or as a call's argument (whose callee's types the compiler doesn't know). Benchmarks level.
  `tests/opt_wide.wika`, `tests/specs/codes.wika`.

- Step 3.5, slice 1 (calls of known fns). Already there: arity of a top-level fn's call (from the prescan), of a
  constructor and of a known class's method; an argument whose static type no check of the parameter takes (a
  literal, a constructor, something declared: `contradicts`). Added: number kinds (`kindClash`, the same rule as a
  typed var's store and a typed fn's result): an f32, a fraction, or a literal out of the type's range going to a
  u32/i32/u64/i64 parameter, and a u64 or i64 going to a num, f32, u32 or i32 one, are `[mix]`, naming the range or
  the conversion. A num argument, an untyped one, and an f32 going to a num parameter still compile: the check decides
  when it runs. Each is an early warning: a reloaded fn's own check at its boundary still runs. Literal arguments of a
  top-level fn or a constructor (its own `init`) take the parameters' types as a typed var's value does (`meet`):
  exact past 2^53, in a list or shape literal too. The prescan notes where each parameter's type is written
  (`Span::typeAt`), read once when a call wants it (`paramType`); a tier's compile, which has no prescan, reads the
  `Sig` tier 1 published, so both compile a literal the same. Not yet: a method's literal arguments (its receiver's
  class is known to tier 1's paths only) and an inherited `init`'s keep the old rule (a number, converted at the
  boundary).
- Step 3.5, slice 2 (nil). The facts that prove locals numbers (`Fun::facts`, now 2048 bits) also hold, at
  `home + NILBIT`, the locals declared `T?` that may be nil here: set at a parameter's entry, by `var x: T?` with no
  value or a nil one, and by storing nil or another such local; cleared by any other store and by a check. A check is
  a nil test the compiler sees (`NilTest`: `x == nil`, `x != nil`, `x` alone as a condition), narrowing the branches
  of `if`/`while` (through `cond`'s true and false facts), `&&`, `||` and `?:`; `if x == nil { return }` leaves the
  else facts after it, as joins already did. Joins keep what holds on every path, so a bit survives only where every
  path may be nil: when the compiler can't tell (a try, an atomic block, a loop that assigns it, a closure's capture)
  the bit goes and nothing is reported. A loop keeps the bits of locals it never assigns. A use as a T is `[nil]`
  (`nilUse`: a field or method, an index, an ordering or arithmetic operator, `+` only on a declared number); one that
  goes where a T is declared (an argument of a known fn, a result, a typed store) is checked with the call checks at
  the end (`nilArg`, `contradicts(d, nil)`). Contract clauses compile their parts on their own and aren't checked.
  Only locals and parameters: fields and call results declared `T?` aren't tracked (a field can change between the
  check and the use). In this repo: one place in std/image relied on a mode implying a table was there; it checks
  now.
- Step 3.5, slice 3 (exhaustive match). Already there: a match on an enum with no else must hold every variant
  [match]. Added: arms of plain strings (`"a", "b" { }`, as number arms: `==`, first holding it runs, nothing runs
  if none does), and on a variable (local, parameter, global, capture) whose declared type is a union of string or
  number literals, a match with no else must hold each literal (number ranges count) [match], naming those missing.
  A subject that is any other expression, or of a type that isn't such a union (nil, true or false among them), is
  not checked: no arm holding it runs nothing, as before. An arm for a value the union doesn't have isn't an error
  (it never runs, but nothing is wrong when it doesn't).
- Step 3.5, slice 4 (untyped locals). Already there: an untyped local made from a number literal is proven a number
  (the facts), and a literal meeting a declared u64/i64 adapts. Added: an untyped local of a fn, never assigned after
  its `var`, whose value is a u64 or i64 (`u64(x)`, `i64(x)`, a typed value, a call of a fn or method with a declared
  u64/i64 result) holds that kind for checks only: meeting a number under an operator, or passed where a num is
  declared, is [mix], which `rt_binop` and the argument check would raise every time it ran. What runs is unchanged.
  Not done, on purpose: nil facts for untyped locals (`var img = decode(..)` then `expect img != nil`, a gpu
  fragment fn's result made optional, deliberate `x.y` on nil in error tests: each would be an error on code that
  runs), and top-level vars (globals any fn may assign). Other kinds (str, list, class) of untyped locals aren't
  inferred: their checks already come from the value where it's written.
- A local keeps a known `u32`, `i32`, `f32` or `f16` initializer's kind for subsequent operators, including
  compound updates with fitting literals where the compiler can see all writes. Assignments that replace the value
  or use an unknown operand leave the local dynamic. An `f32` comparison rounds an adapting literal or numeric
  operand to f32 before comparing, as in a shader.
- Step 3.5, slice 5 (`wika check`). It compiles the entry and its imports without running top-level code, and the
  compiler goes on past an error, so it lists every [mix], [arity], [nil] and [match] (and the rest) in one run, each
  with its fix; exit 1 if any. README and spec say agents run it before the tests.

Step 4, slice 1 (vectors as values, in the runtime; every tier through its helpers):
- A vector is its own kind, `Vec` (`wika.h`: its f32s inline, cid its size), no longer an f32s: immutable, `==` by
  value (and as a map key: `vecHash`), `typeOf` "vec3f", printed `vec3f(1, 0.1, 2)` (each f32's shortest digits),
  json `[1, 0.1, 2]`. `len(v)`, `v[i]`, `for x in v`, swizzles, `v.length()` and the rest, elementwise `+ - * / %`
  and `floor`/`sqrt` as before; `f32s(v)` converts. vec2h .. vec4h are the same kind on the CPU, their components
  rounded to f16s. A matrix stays a list of its columns, each a `Vec`. freeze copies one (or shares it where it is
  found), isolates send it (tag '4'), images keep it.
- `v.x = e`, `v.x += e`, `v[i] = e` on a variable make it a new vector, as gpu fns already did: a local, global or
  captured var declared a vector (`vec@set`/`vec@at`), or an untyped one whose value is a vecNf(...) call
  (`vec@put`/`vec@putAt`, which set an object's field or element instead if it has since been given one). A vector
  another variable holds doesn't change. Elsewhere (`box.p.x = 3`, a var of unknown value) it raises
  "a vector is a value", saying what to write. A gpu fn's storage write gives its group a new vector, so a variable
  that held the old one keeps it (`gpu_eval.cpp`'s `update` no longer writes in place); the one test relying on that
  changed.
- A loop `p = p + d * 0.5; p.x += 0.0001` on vec3fs 304 -> 91 ms (a `Vec` is one small cell; an f32s was a handle
  and a malloc'd buffer). Benchmarks level. `tests/specs/gpu_fns.wika`.
- Not yet: an IR vector kind (step 4b: components in registers, no cell per operation); matrices as values (still
  lists, so `m[0] = v` changes a shared one); a field's `v.x = e`; a typed field or list element of vectors still
  checks the kind through the helper.

Step 4, slice 2 (vectors unboxed in the optimizing tier, every arch):
- The compiler knows a value is a vector the way it knows a u32: a kind ('2' '3' '4') for a declared vector (var,
  parameter, global), a vecNf(...) call, an untyped var a vecNf(...) call made (a guess: nothing it decides depends on
  it but the optimizing tier's speculation), and the result of arithmetic or a swizzle on one. No [mix] comes of it.
  It passes the optimizing tier hints (`compile.h`'s `vecSides`, `vecHint`; the other generators ignore them).
- gen_ir.h then computes on components, numbers that are each an f32: `+ - * / %` elementwise (in doubles, then
  rounded: the runtime's bits), `v.x` and swizzles, `vecNf(x, y, z)` and `vec3f(x)` (now `vec@fill`), and
  `v.x = e` / `v[k] op= e` with a constant k, boxing each result (H_VEC2 .. H_VEC4). An operand it can't see made is
  read behind a check of its header (C_HDR: a Vec of that size) as ELEM 'f' of its VECBASE; a failure resumes pass 2
  there, so a wrong guess costs a deopt, never a wrong answer. OSR's entry unboxes such a local once (`typedInts`).
- `Passes::vecBoxes` (before checks are hoisted and f32Kinds): a phi of boxes of one size is a phi of each component,
  a component's read of a box the number it boxed, a header check of one true; a box hot code makes only for pass 2
  is made where pass 2 is entered instead. So a loop's vector is its components, singles after f32Kinds, with no box
  a step. On wasm a box only REENTER reads is made in its rare way, as a u64's.
- `p = p + d * 0.5; p.x += 0.0001` on vec3fs, a million steps in one call: 91 -> 8 ms natively (304 before slice 1),
  12.6 ms x86_64 under Rosetta. On wasm about 80 ms, level with the same loop written in f32 scalars there (60 ms:
  wasm's OSR'd loop is the limit). Benchmarks level. `tests/opt_vecval.wika`, deopt stress included.
- Not yet: vectors as call arguments and results, fields and list elements (each a box, its read a check);
  comparisons, matrices (the helper); SIMD registers (the components are scalars); vec2h .. vec4h (their
  constructors round to f16 in the runtime).

Step 4, slice 3 (`-v` and the vector methods on components):
- `-v` is each component's `0 - c`, rounded. `v.length()`, `v.dot(w)`, `v.distance(w)` (nums: sums in the
  runtime's order from 0, then FSQRT) and `v.normalize()`, `v.cross(w)` on a vec3f (vectors, their components
  rounded) compute on components when the receiver's kind is a vector (`vecMethod` -> `VH_METHOD`); any other
  receiver, or a wrong guess, takes the call or the deopt as before. Both passes tick the same at the call.
- A loop of `length`/`dot`/`normalize`/`cross` on vec3fs: 517 -> 30 ms natively, 78 ms x86_64, 318 ms wasm. Benchmarks
  level. `tests/opt_vecval.wika` (results checked against `WIKA_OPT=0`, NaN for a zero vector's normalize included).
- Not yet: the same list as slice 2's.

Step 4, slice 4 (vectors in typed fields and through typed parameters):
- A field declared a vector (`var pos: vec3f`): a read site's cache filled from one records its (class, slot)
  (rt.cpp's `vecSlot`), and the optimizing tier takes the slot's value as a vector of that size, read behind its
  header check as any. Its store sites' caches fill too (bits 32 and 37, the size in 38..40): tier 1, taking it
  for a number's, still misses to `rt_setf`; the optimizing tier stores straight to the slot behind a check of the
  value's header (none for a box it made). A site whose classes differ in it takes the generic way.
- A parameter or result declared a vector: its type check is the header's, inline (the helper on a cold way), and
  none for a box the code made; `vecBoxes` drops a check of a box or a phi of boxes of that size. So an inlined
  `fn mid(a: vec3f, b: vec3f): vec3f` makes no box a call.
- 8 bodies stepped `b.vel = b.vel + g * dt; b.pos = b.pos + b.vel * dt` (untyped `b`), a million steps: 130 -> 27 ms
  natively (tier 1's 111; before, the optimizing tier guessed the field a number and deopted), 97 ms x86_64, wasm
  176 -> 119 ms. A million calls of an inlined typed vector fn: 43 -> 6 ms natively (19 not inlined), wasm 91 ->
  62 ms. Benchmarks level. `tests/opt_vecval.wika`: fields, a same-named untyped field holding a number, the errors a
  wrong value gives, deopt stress.
- Not yet: an untyped field holding vectors (the guess is a number's: a deopt, then generic code), list elements,
  comparisons, matrices, SIMD registers, vec2h .. vec4h.

Step 4, slice 5 (swizzles and methods of values the optimizing tier knows are vectors):
- On a value of no kind the compiler knows (a typed vector field's, as `b.pos.x`, `b.vel.length()`), a swizzle or
  vector method gets a hint of size `VH_ANY`: gen_ir computes it on components where it knows the value a vector of n
  (a box it made, a typed field's read: `vecSize`), with the swizzle's letters checked against n; else the field read
  or call as ever. Both passes tick the same at those calls.
- A bug this found, from slice 1: a method call's cache compares the header's class id alone, and a Vec kept its
  size there (and a Wide its sign), so `o.length()` at a site that cached class 3's method ran it on a vec3f. Both
  now keep theirs in `nslots` (vecHeader: the size at bit 16), and `cid` is zero for every kind but Inst.
- 8 bodies' `b.vel.length()`, `.dot`, `.normalize().x`, `.xz.y` a step: 85 -> 13 ms natively, 17 ms x86_64, 66 ms
  wasm. Benchmarks level. `tests/opt_vecval.wika`: a class with x, y and its own length() at the same sites as
  vectors, a vec2f field's `.z` and a dot() of a number or another size (the errors as before).
- Not yet: the same as slice 4's.
Step 4, slice 6 (matrix values)
- `mat2x2f`, `mat3x3f` and `mat4x4f` store their columns inline. Indexing and iteration return vectors. Column
  assignment on a matrix variable creates a new value, and equality and map keys use the component values.
- Plain code and the CPU GPU evaluator share the f32 matrix multiplication order. A list of vectors still
  converts at a matrix parameter or store. Plain arithmetic on legacy lists of columns retains its behavior.
- Packing, JSON, freeze, isolate messages and image serialization handle the matrix value kind.

Step 4, slice 7 (vector comparisons and typed list reads)
- Hot vector equality compares components and preserves the runtime's equality rule for two references to the same
  vector containing NaN. The compiler passes vector element types through `xs[i]` for a `list<vecNf>`.
- The optimizing tier can use the vector size observed at an untyped field read. Later reads check the actual
  value, so the same field can still hold a number or a different vector size.

Step 4, slice 8 (half vectors and half arithmetic)
- `f16` rounds at plain function boundaries and through arithmetic. `vecNh` retains its precision through
  arithmetic, swizzles, calls, isolate messages and freeze. Typed vector boundaries convert between f16 and f32
  components. Arithmetic with two vectors of different precisions asks for an explicit conversion.
- A swizzle assignment on a vector variable builds a replacement value. Each destination component may appear once.
- Vector length, dot, distance, normalize and cross use f32 intermediates in plain and GPU functions.
  Plain vector methods used to accumulate in f64, so values near rounding boundaries can change.

Step 4, slice 9 (packed vector arithmetic)
- Pairwise f32 vector arithmetic uses packed registers on arm64, x86-64 and wasm. The optimizing IR
  can load a value's components directly and reuse the packed result of another arithmetic operation.
  Swizzles and most loop phis use component values. Half vectors use scalar rounding.
  Dynamic reads and updates of known vectors select their components in registers. Reads keep the language's
  truncating index behavior and updates check that the index is whole.
  Vector and matrix replacement share the update helpers. Compound swizzles and column updates allocate
  only the replacement value in the runtime.

Step 5, compiled GPU calls and dispatch
- Pure GPU functions can lower from the typed GPU unit into the same optimizing IR as plain functions.
  The builder handles scalar, vector, matrix and struct values, small local arrays, indexing, swizzles,
  matrix products, vector methods, math built-ins, constant tables, wide conversions, branches,
  match, loops and calls it can inline. Shader entry points with value arguments, uniforms and read-only packed
  scalar, vector, matrix or struct storage can run directly, as a four-lane quad, or in CPU draw batches on native and
  wasm. Read-only storage accepts packed buffers and ordinary Wika values, with dynamic bounds checks.
  Texture loads, dimensions and sampling share the evaluator's image and sampler checks. Compiled quads use its
  derivative calculations, including the gradients for implicit texture levels and discarded helper pixels.
  Texture tables use the same opaque black image for empty slots.
  Fragment discard skips that lane's result.
- Direct GPU functions with storage groups can compile reads, writes and atomics over packed buffers
  and ordinary Wika values, including workgroup storage supplied to direct calls.
  Direct calls with storage effects read uniforms and textures where they are used, including aliases of earlier writes.
  Fragment shaders can use the same storage path in direct calls and in CPU draws
  with integer or normalized color targets. Floating-point attachments can also use it when the fragment's
  results can be compiled as raw words. Pure fragments that construct raw colors with `f32FromBits` can use the
  same format for results and incoming varyings. Other eligible pure fragments retry with raw words if their results
  contain a NaN. Quad previews, out-of-triangle lanes and discarded helper lanes suppress storage writes.
- 1D dispatches with disjoint, word-aligned storage buffers can compile to a range loop. For parallel ranges,
  writable storage uses the invocation's global x index. Read-only storage can also use a constant index or a remainder
  with a constant divisor. A leading length guard can shorten the range
  for a padded workgroup. Scalar, vector, matrix and struct uniforms can be Wika values or their packed bytes.
  Packed scalars, vectors, matrices and structs use the same WGSL layout as `gpuPack` and preserve padding.
  This includes f16 scalars and vectors in mixed-width records.
  The compiler handles 32-bit and 64-bit atomic operations when each invocation owns its storage element.
  Packed and ordinary Wika record fields can contain atomics alongside other scalar fields.
  Updates to ordinary records preserve the identity of a shared map.
  The same buffer loop vectorizer handles eligible arithmetic. Native and wasm workers can each run a checked
  range of whole workgroups. Views with the same base and stride can share a range when each invocation uses
  only its own element. Independent ranges support subgroup IDs, election and uniform broadcast.
  A single-store kernel can run over overlapping buffer views by snapshotting each batch's inputs before it writes.
  Packed scalar, vector and record stores through overlapping views can also compile for 1D and 3D dispatches,
  including when lanes overlap within a single view. Their code evaluates each
  store's right-hand side for the active lanes before committing it. Local values and match selectors persist across phases, divergent branches run in
  source order, and loops track which lanes continue, break or return. Dynamic gathers and scatters can index
  outside the invocation range. On a gather failure the current store writes nothing. On a scatter failure
  writes from earlier lanes survive. These rules also apply to short buffers indexed by the invocation ID,
  including disjoint views whose fast range preflight rejected them. Small local arrays and vector components
  can also be indexed and updated within those phases. Packed storage assignments can target a vector component or
  a matrix column, including a component selected within a column. These stores preserve padding and check each
  index in lane order.
  When a packed uniform shares bytes with writable storage, ordered dispatch reads it at the point of use.
  Uniform snapshots and live reads both preserve f32 words for bitcasts and packed stores.
  Ordered kernels without helper calls or textures can also use ordinary integer lists. A mistyped element
  reports its original argument error in the same order as a bounds error, before the current store commits.
  The compiler can inline helpers that read storage without writing to it. A helper whose body returns one
  expression can report a dynamic bounds failure in source order across the batch.
  Ordered kernels can load and sample textures, including through texture tables, when levels share backing bytes
  with a storage buffer. Within an expression, each texture operation and its arguments retain lane order. A bounds
  error in a store's value occurs before the store commits any writes. If a texture decides the destination index,
  its read sees earlier lanes' writes during that store. Float texels can keep their raw words through a packed
  store, including signaling NaNs and signed zero.
  The previous dispatch bytecode in `gpu_vec.h` has been removed.
  Packing, subgroup operations and meeting state are shared by the compiler and evaluator.
  CPU `gpuMap` reuses compiled calls for eligible scalar and vector kernels, including on workers. Kernels that can
  preserve raw f32 words retry a batch with that representation when ordinary compiled code encounters a NaN.
  Staging keeps the inputs available if either compiled path needs the evaluator. Worker entries run without
  safepoint polls. Profiled maps still use the evaluator.
  Cross-lane subgroup operations and barriers in these kernels use workgroup replay, which retains earlier
  reads and applies each write once. Packed workgroup lists, values and atomics are zeroed for each workgroup.
  Packed storage with data-dependent indexing and contended atomics can run in a compiled serial range.
  Serial ranges derive 3D invocation IDs from the workgroup grid and read and write ordinary Wika storage values,
  preserving shared reference behavior for lists and maps. They also support images, texture tables, and samplers.
  Dispatches accept const and immediate parameters. Bitcasts of const and read-only immediate values preserve their
  input words. Dynamic indices retain their source-located bounds errors.
- Scalar storage bitcasts preserve raw f32 bits through packed reads, writes, selection and negation, including
  record fields and serial gathers. Scalar math builtins use the evaluator's f32 operations on those same words.
  Integer-to-f32 conversions can also feed bitcasts and raw render results after rounding. Observed scalar arithmetic
  uses the same operation as the evaluator on raw operands, including when both carry NaN payloads. Packed copies and
  record constructors in ordered stores keep raw f32 components through selection and swizzles, preserving signaling
  NaNs, signed zero and layout padding. Scalar and aggregate locals keep raw words when every whole-value assignment
  preserves them, including across divergent branches. Reading a component of such a value also preserves its bits.
- Detailed `gpuDispatch` profiling can compile scalar packed kernels. Its source counts, lane fill and loop-trip
  histograms use the same active lanes and uniform expressions as the evaluator. Dispatch uses a separate instrumented
  entry point when the caller requests a profile.
- Draws whose floating-point results cannot be kept as raw words, more general overlapping writes, other storage layouts,
  dispatch bitcasts after arbitrary floating-point expressions and functions beyond the compiler's size limit still use the existing evaluators.
  Texture reads from levels backed by a writable buffer still use the evaluator when ordered dispatch is ineligible.
  Removing `Run` and `Gang` still requires preserving lane order for general overlapping effects and retaining
  raw f32 bits through arithmetic and floating-point render results. GPU profiling still uses the evaluator for
  draws, maps, and dispatches outside the compiled profiling subset.
  `WIKA_GPU_TREE=1` forces the evaluator for comparison on native
  builds. The conformance suite runs both CPU call paths.
- `wika check` and the language server report `[gpu-cpu]` when a GPU function or compute dispatch requires the evaluator.
  Compiled calls and the evaluator share the argument and result checks and convert their layouts directly.
- GPU `u64(x)` and `i64(x)` accept explicit casts. On the CPU and in WGSL, f32 casts to wide integers
  truncate and saturate at the integer limits, and wide integer casts to f32 round once to nearest.
- f32 casts to `u32` and `i32` likewise saturate at the integer limits in both CPU paths and WGSL.

Step 6, buffer views
- `b.as(u32s, at?, n?)` shares the backing allocation. The byte offset is relative to the current view.
  The start must be aligned, and an omitted element count consumes all remaining bytes if they fit exactly.
- A send invalidates every sender view and preserves the offset, length and element type of each view sent.
  Atomic rollback restores overlapping writes in reverse order. Parallel writes to overlapping views require
  the same offset and element width so each iteration owns the same bytes through either view.
- The x86-64 vectorizer checks address ranges and element widths. Store-to-load forwarding already clears
  all cached element reads on an element store.

Step 6, SIMD buffer loops
- Typed f32 loops use 8 lanes on AVX2, 16 on AVX-512, and 4 on NEON and wasm SIMD. F64 loops use 4, 8,
  and 2 lanes respectively. The NEON and wasm lowerings handle straight-line floating-point buffer loops.
- The loop checks byte ranges before vector stores and uses scalar iterations for overlapping ranges with
  different bases or strides. The scalar tail also handles leftover elements and pending safepoints.
- A typed floating-point buffer store indexed by an expression other than the range counter reports
  `[slow-scalar]`. In a `fast fn` this is a compile error.
- A range loop that adds elements of a `u32s` or `i32s` buffer to a matching wrapping accumulator
  can sum the checked range in SIMD. It resumes scalar iterations when a safepoint is pending.
  Floating-point reductions still add in source order.
- `f32x8(0)` splats a single value and `f32x8(xs, i)` loads eight consecutive elements from an
  `f32s`. Eight numbers or a combination of vectors and numbers can also construct one. Lane
  arithmetic rounds to f32 and `v.sum()` adds the current lanes in order. This provides an explicit
  way to group a floating-point reduction. The optimizing tier can keep the accumulator unboxed,
  with checked loads and arithmetic in two four-lane registers.

## Migration

| Change | What it breaks here | Tool |
|---|---|---|
| u32/i32 wrap in plain code | 1 line of plain code uses them (`tests/specs/gpu_fns.wika:81`); the boundary tests (`gpu_fns.wika:83-85`, `buffers.wika:38-46`) keep raising | none needed |
| `num` is `f32` in gpu fns | 230 in the 11 files with gpu fns, and 61 lines of gpu source in test strings (the rest of the estimate's 468 was plain code), and the `type`s CPU and GPU share (`std/rays`, `std/mesh`: their versions bumped) | done: `wika check --fix`; a note (`gpu-num`) for a release, then an error |
| u32 `-` `/` integer in gpu fns | code that relied on `0 - 1` stopping at 0; `minus` becomes dead | a note on each u32 `-` for a release |
| `[mix]` in gpu fns | implicit f32/u32 arithmetic: 29 test lines, none in std (f32-to-u32 stores still convert: see step 3's rest) | the error's fix |
| Vectors stop being f32s | `std/rays/rays.wika:540` and `:1068` (checked `typeOf == "f32s"`), `gpu_eval.cpp`'s `update` (wrote a storage vector in place for its holders), 6 lines of `tests/specs/gpu_fns.wika`; `Layout.pack` reads `v.len()` and `v[j]`, which work | done, by hand |
| Exact u64/i64 | `typeOf` says `"u64"`; untyped `k + 1` raises; `opt_typed.wika`'s sum took `num(...)` | done; the error says how |
| Builtins `u32() i32() f32() num()` | `bench/ts/js.wika:15` defines `i32`, `tools/wasm-reloc/cases/*` define `f32` | check user fns may shadow builtins |

tools/ts emits only `num str bool list map fn any` and shapes, so translated TypeScript is unaffected.

## Decisions

1. `num` in gpu fns: rename to `f32` with a rewrite (one meaning per type), or keep it as f32 there for good
   (no churn, one exception). Recommended: rename.
2. Mixing: `[mix]` for known types, as WGSL does (recommended), or gpu fns' "float wins" rule everywhere.
3. u64/i64 in plain code: exact, with a box in untyped places (recommended), or keep "a double, exact to 2^53" and
   accept a second meaning.
4. The marker: `fast fn` (recommended), `hot fn`, or none, with notes only.
