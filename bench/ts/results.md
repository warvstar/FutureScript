# Phase 0: JS operator semantics as wika helpers

Kernel (`kernel.mjs`): 20M iterations of `%`, a number used as a condition, `<<`, `|0` and `^`. All five compute
the same result. Apple M-series, best of 5 in one process (`sh bench/ts/run.sh`).

| Version | Best (ms) |
|---|---:|
| `idiomatic.wika`: what the translator emits when it proves the types and ranges | 499 |
| `generic.wika`: every differing operator a `std/js` call (`js.wika`) | 2881 |
| `inline.wika`: the helpers' number fast paths written in place (a stand-in for intrinsics) | 467 |
| Node (V8 JIT) | 122 |
| Node `--jitless` (V8's interpreter; QuickJS is usually slower still) | 530 |

Each helper alone, added to the idiomatic kernel: `js.rem` +90 ms, `js.truthy` +710 ms (its `typeOf` string
compare), `js.xor(js.bor(js.shl(..)))` +1220 ms. With `WIKA_OPT=0` the generic kernel takes the same 2967 ms: the
optimizing tier recovers nothing from the helpers.

Findings that set the plan:

- Generic helpers cost 5.8x. The translator must use TS types and local inference to emit plain wika operators, and
  the few helpers left need to be cheap: inline fast paths (or intrinsics) rather than calls.
- Fast paths in place cost nothing (467 vs 499 ms), so intrinsics are the right shape if helpers stay hot.
- Idiomatic wika is 4x slower than V8 here because wika's `%` and bitwise operators are runtime calls in every tier
  (`src/rt.cpp:499`, `src/opt_passes.h:171`). Computing them inline is a win for all wika code (phase 6).
