# An optimizing tier for wika

Status: on by default, natively (arm64) and on wasm; `WIKA_OPT=0` turns it off (on wasm: `opts.opt = false` in
`web/wika.js`, which `web/run.mjs` sets for `WIKA_OPT=0`). Natively, phases 1 and 2 are done, with the pieces of
phase 4 that sieve needed, OSR, contracts, and inlining (phase 3: direct calls and methods, polymorphic ones too). On wasm
(`src/lower_wasm.h`) it has all of that too (see Lowering). Read this before changing
`tierUp`, the inline caches, or the frame layout.

What exists:
- `src/opt.cpp` compiles `compile.cpp` a second time in `namespace opt`, over `src/gen_ir.h` (`WIKA_OPT_TU`). The
  translation-unit-wide state moved to `src/compile_state.h`, shared by both. `tierUp` tries `optTierUp` first; a
  function it can't compile (a few rare forms) goes to tier 2.
- `src/ir.h`: the IR and on-the-fly SSA (Braun et al.) over tier 1's locations. `src/lower_a64.h`: the passes below,
  block order with cold code last, critical-edge splitting, types (a number in a d-register, or boxed in an
  x-register), live ranges with holes, allocation with phi hints and spill-slot reuse, emission.
- **`try`.** A catch is a landing: a block with no predecessors that a throw enters with only the value thrown
  (x0), a root of the graph as the entry is (a virtual root sits above both, so nothing before a try dominates its
  catch or what follows it, and no value is assumed to be in a register there). While a try is open, each frame
  location written is also stored to a copy in the frame (`TSTORE`) that the landing reads (`TLOAD`). The record is
  tier 1's ten words, in this code's frame; a function with a try saves every callee-saved register, since a throw
  leaves them as the code it unwound left them. Loops holding a landing get no hoisting (`tests/opt_try.wika`).
- **Declared effects** (`EFFIN`, as tier 1's `effectsIn`: the caller's allowed effects and who in two locations, given
  back at the one exit every return goes to) and **steps** (`FUEL` at the entry and each back-edge, rt_fuel with live
  registers saved; counts match tier 1's exactly, OSR included: `tests/opt_effects.wika`, `tests/opt_steps.wika`).
- **Functions that make lambdas** (tier 2 too): tier 1 records each lambda it compiles in a function (`LambdaSite`:
  its `Fn`, its captures, the parser's state past its body); tiering makes the same closure, its captures found again
  by name (this parse may keep a local in another register), and parses on from there. A hot lambda tiers up
  itself: tier 1 gives each lambda it compiles a `Tier` of its own (keyed by its stub, so a reload never retires code
  an old closure may still call), with its text from its parameters and its captures as the locals of a stand-in for
  the function it was made in (their declared types, a captured `self`'s class); captures are `CAPLOAD`/`CAPSTORE`
  on the closure (`tests/opt_lambdas.wika`).
- **Contracts** (tier 2 too): a function's `requires`/`ensures` and a method that checks its class's invariants tier
  up like any other. The tiering parse has no prescan, so it scans the clauses from the function's own text
  (`declScan`) and compiles them as tier 1 does; the Tier records whether a method checks invariants
  (`Tier::inv`). The invariant record (the previous one, self) is two words in the frame, linked by `INVENTER` and
  unlinked by `INVLEAVE` (`tests/opt_contracts.wika`, the reload test "a class with optimized methods gains an
  invariant"). A function with a contract isn't inlined.
- **Inlining.** A direct call to a function tier 1 marked inlinable (no lambdas, declared effects,
  initializer or class; nothing that suspends or opens a transaction; under 600 characters of text) is parsed in
  place (`Gen::inlineBegin`, `Compiler::inlineCall`), at most two levels deep (a recursive function too: in itself twice deep, fib makes a quarter of
  the calls; wasm 11.0 to 8.4 ms, 1.11x C, native 0.89x). The callee's locations are its own SSA variables, x0..x2 included (`Func::varOff`, `INL_VARS` apart); its
  arguments are the values the call would pass; its returns join at one block, where its declared result type is
  checked as the call's would be. Pass 2 inlines the callee too, where pass 1 did (`Gen::inlinedAt`), so inlined
  code has resume points of its own: it speculates from the callee's tier-1 feedback throughout, side effects and
  all, and a guard that fails resumes pass 2 inside the callee, after what it has done. Nothing runs twice, and no
  tier-1 frame is built for the callee: pass 2's copy of it is generic code in the caller's frame. Pass 2 runs that
  copy only if no poll ran code since the compile (`C_EPOCH` with flags 1, which `quietEpochs` keeps) and, for a
  method, the receiver's class is the one inlined (`Compiler::inlineOrCall`); otherwise it makes the call. A function
  that inlined anything is always compiled with pass 2, and pass 1 checks the epoch (`C_EPOCH`) before each inlined
  body, resuming pass 2 before the call if a reload ran: a call under way, inlined or not, goes on in the code it
  began in, so only a new one needs the check. `quietEpochs` drops the checks no code can have run before since the
  last check or the entry (only a poll bumps the epoch: in this thread, in a call, a helper or a generic operation);
  in fib, inlined in itself, three a call are left. A method with stores (`p.step(dt)`, three fields updated) took
  19.1 ms to 6.3 ms, as fast as the body written in place.
  A reload that changes or moves an inlined function retires the code that inlined it
  (`Tier::inlined`). An error inside inlined code reports a frame per inlined call: each line in its line table
  carries the inline site (`(site + 1) << INL_SHIFT`, `Code::inl`), which the stack walk expands
  (`tests/opt_inline.wika`, `tests/opt_inline_trace.wika`, the reload test "a function inlined into running optimized
  code changes"). A callee whose inlining fails to compile is called instead on the next try.
- **Method inlining.** Tier 1 records each method call's cache (`Fun::callSites`, in parse order, like field
  accesses). Where it saw one class and that class's method is inlinable (methods qualify as functions do, less
  invariant-checking ones and `init`), pass 1 checks the receiver's header (`C_HDR`, resuming pass 2 before the call)
  and inlines the method with self the receiver; the check then makes the receiver's field reads inside it plain
  slot loads. The reload test "a method inlined into running optimized code changes" covers retiring it.
  A site whose cache has held 2 to 4 classes (`polyIC`, as for fields), each one's method inlinable, tests the
  receiver's header against each, the cache's own class first, and inlines that class's method (classes that share
  one, a subclass's inherited method, one way); only the last test is a check, the epoch check comes before them all,
  and the ways join before the tick after the call. Pass 2 (`Compiler::inlineWays`) inlines the same methods in the
  same order behind the same tests, so their ticks are pass 1's, and makes the call if a poll ran code or none matched.
  A site where one class's method can't be inlined inlines the cache's class alone. `area()` over four shapes (one
  a subclass): 45 to 6.7 ms (`tests/opt_poly.wika`, `WIKA_OPT_NOPOLY`).
- **Speculation without frame states.** Pass 1 compiles the function with guards; if it placed any, the function is
  parsed again into the same IR as pass 2, generically and cold. A guard that fails jumps into pass 2 at the same
  generator call (its "tick"), and SSA construction carries every location's value across that edge, so nothing
  is rebuilt and nothing runs twice. What is speculated:
  - operands of arithmetic and comparisons are numbers;
  - a field whose tier-1 inline cache holds one class: a header check, then the slot read or written straight
    (stores also check no transaction is open; a `num` field checks the value; a class with invariants is left
    generic). Code that speculated on stores is retired by a reload, since a field may have got a type;
  - a field whose cache has held 2 to 4 classes: tier 1's miss (rt.cpp `icFill`) keeps each class it replaced
    with its slot (`polyIC`; a fifth makes the site megamorphic, generic). Pass 1 tests the header against each,
    the cache's own class first, and reads or writes that class's slot; those sharing a slot share one way, and only
    the last test is a check (`tests/opt_poly.wika`, `WIKA_OPT_NOPOLY`). Reading `.x` from four classes: 6.5 to 2.9 ms.
  - an index whose tier-1 site only ever took the list fast paths (its cache word, zeroed by the other paths):
    kind, transaction and bounds checks, then the element. A list of booleans may hold a byte each (`List::bits`,
    below), so the index is in range of the values or of the bytes (the other's length is 0); both ways are
    inline, the bytes first where tier 1 saw them (the cache's second word). A byte store checks the value is
    true or false unless it is a constant;
  - an index whose tier-1 site only ever took typed buffers of one type (that type in the cache's val's top byte,
    natively): kind and type checks (`C_BUFET`), the buffer's numbers and length (`BUFBASE`, `BUFLEN`), the bounds
    check, then the element as a number (`ELEM` sub 'd' 'f' 'i' 'u' 'b'). Stores speculate only f64s and f32s
    (no range check to make); an f32 store isn't forwarded to a later load (it reads back rounded). Not on wasm.
    `WIKA_OPT_NOBUF`;
  - safepoints: one that may have run code (`pollEpoch`: a reload, a typed line, a patch) resumes pass 2.
- **Vectorized loops** (`Passes::vectorize`, x86_64 with AVX2 or AVX-512): a counted loop over typed buffers or
  lists of numbers whose body is element reads and writes at the counter, arithmetic, and ifs on compares of numbers
  (both ways run, under masks) gets a `VLOOP` before it, which does the iterations it can a vector at a time, the
  same bits as the scalar code, and the loop the rest
  (`docs/x86-64.md`, `tests/opt_vec.wika`, `WIKA_OPT_NOVEC`, `WIKA_SIMD`).
- **Inline slots.** An instance's slots are just after it, sized when it was made, until a field it has no room for
  moves them out of line (rt_setf), which sets `INST_OUT` in its header's typed byte. So a header check that saw it
  clear makes `SLOTS` the instance's address plus its size, not a load (`tests/opt_slots.wika`). An instance is made
  with room for the fields its class's methods (and its superclasses') name (`Class::minSlots`), so the first, made
  before the layout has them, doesn't move and has the same header as the rest (it used to move, malloc'd). One that
  does move has a header of its own: the caches count both as one class, and a field site's ways are a slot and
  whether it is inline. nbody: 16.2 to 11.5 ms (its Sun is the first Body made).
- **Clean-up**, iterated: checks propagate along dominance; operations on numbers take their number forms; available
  checks and loads (a fixpoint over loops) drop repeats and forward stored values; a slot read's ABSENT check merges
  into the number check after it; equal constants are one value.
- **Loops:** each has a resume point at its entry. Checks of values from before the loop that every iteration makes
  are hoisted there (list kinds, number checks, and in loops that call nothing headers and the transaction state),
  then the loads they make safe (an instance's slots, slots nothing in the loop stores to, a list's elements and
  length, these from any block of the loop: a list's can't fault); the two alternate until neither moves.
- **Lists of booleans** (a runtime change, for sieve): a list that has only ever held `true` and `false`, pushed
  onto it from empty, keeps a byte each in `List::bits`, its values (`vals`) empty with no room, so that every
  fast path on the values misses into the bytes' own (tier 1's index and push, inline on both targets; `len` adds
  the two lengths). Anything else stored or pushed makes it values for good (`List::v()`, which all other runtime
  code reads through). sieve: fill 73 -> 21 ms, the loop 55 -> 48, best 100 -> 77 natively (C: 21) and 105 -> 82
  on wasm. Which of the two a list is goes by its bytes' pointer (a `cbz`), not a failed bounds check.
- **Whole-number loop counters** (`Passes::intIndices`): a phi at a loop's head that starts at a whole number and
  goes up or down by the same loop-invariant whole number, and indexes a list, gets a copy as a raw integer (a phi
  of `INTOF` of the start, `IADD` of the step), which the index's bounds check (one unsigned compare with the
  length as a raw integer) and the element's address use, with no conversion. A start or step that isn't a
  constant is checked whole (`C_WHOLE`, |x| < 2^53) at the loop's entry, failing to its resume point. Whole steps
  from a whole start under 2^53 keep the number exactly the copy until it passes 2^53, after which (the step's
  sign never changes) neither comes back into any list's range (`tests/opt_int_index.wika`; `WIKA_OPT_NOINTS=1`
  turns it off). With the safepoint's call and its epoch check out of line, sieve's loop went 48 -> 37 ms (best
  77 -> 57 natively, 82 -> 63 on wasm).
  Its compares in the loop with what the loop doesn't change are of raw integers too (`C_ICMP`; the bound checked
  whole at the entry, or a list's length, or a constant). Where the loop's own test (the head, or a block it jumps
  to) bounds the counter the way it goes (`<`/`<=` going up, `>`/`>=` down, a step not a constant checked above 0),
  the number itself goes: each use reads `FOFI` of the copy, made in the head for hot uses and on the edge into
  pass 2 for its resume points (an edge block of its own), so the loop carries no floating-point add. The counter
  stays under the bound, which is under 2^53, and its one step past it rounds as the add would. (Applied after
  every loop is found, inner ones first: the edge blocks would hide an inner loop's entry.) Going up under such a
  test, a raw bounds check of the counter where the test's true way dominates, against a length the loop doesn't
  change, is made once at the entry instead (start >= 0, the bound <= the list's whole length: bytes' plus values',
  one of them 0), failing to the resume point; not under another compare of the counter (`if i < len(xs)`), whose
  bound may well pass the length. An inner loop's entry reuses what an enclosing loop's entry made: a value
  checked whole there is not checked again (its raw copy is good in all that loop's blocks), and a start that is one
  more than an enclosing counter going up under its bound (below 2^53, so the sum is exact) is that counter's raw
  copy plus 1, unchecked. nbody's inner loop runs about twice per entry: 20.3 -> 17.4 ms natively (C 8.8). A store of `true` or
  `false` into a list tier 1 never saw as bytes tries the bytes first.
- arm64 layout (`chain()`, `WIKA_OPT_NOCHAIN=1`): a jump to a loop's test (its head, or a test-only block the head
  jumps to) makes the phi moves and the test itself, so the back-edge is the loop's one branch; where an element
  read's two ways meet goes right after the likely way (the other is marked `unlikely` and jumps back); a branch
  whose false way is cold runs on into its true way. Loops for constant hoisting are found by back-edges, and a
  register copy's region by its blocks' predecessors, not by the order. sieve's loop: 42 -> 35 ms; the bench's
  kernel (OSR, no tier-1 feedback for the loop after the first) 70 -> 63.
- A check folded into a jump drops its operands (they kept values alive).
- **Integer operators and `%` inline** (docs/typing.md, step 1). `%` on numbers is `FMOD` (a - b * floor(a / b),
  no fused multiply, as `rt_binop`). Where pass 1 speculates, `& | ^ << >>` check each operand a number and an int64
  (`C_WHOLE` flags 1: -2^63 <= x < 2^63, as `rt_binop` takes them) and a shift's count 0..63, then work on raw
  integers (`IBIN`) and make the number with `FOFI`; anything else resumes pass 2, whose `BIN` asks `rt_binop`.
  `Passes::rawFolds` (`WIKA_OPT_NORAWFOLD=1`) drops `INTOF`/`C_WHOLE` of a `FOFI` whose raw integer is known under
  2^53 (a counter stepping by 1, `& k`, `>>`, & | ^ of such), so `(h ^ (i & 255))` converts nothing.
  `tests/opt_bits.wika`. An FNV hash loop 2.2x faster, pixel packing with `%` 7x.
- **Declared whole-number types inline.** A u32 or i32 parameter, var store or result is checked inline
  (`C_ISNUM`, `C_WHOLE`, range compares), the helper's `TYPECHK` only on a cold way where that fails (it raises). A
  u64 or i64 is a box (a `Wide`): its check is the helper's, as a `HELPER` call whose result is the value (a number
  made one). Past any check of a number type the value is a number (`NUMOF` flags 1), and a `num`
  check of a value already known a number goes (at the IR's build, and in `strengthen`). `tests/opt_typed.wika`.
- **Typed fields keep the cached store.** The field cache's slot says what a store must be: bit 32 a number, bit 34
  whole in 0..2^32, with bit 35 in -2^31..2^31 (a u32's, an i32's). Tier 1 checks that inline; the optimizing tier
  guards it (`C_WHOLE`, range compares) before `SETSLOT`. Other typed fields still store through the runtime.
  `tests/opt_fields.wika`.
- **A var declared a buffer** is indexed inline from its declaration (the parser passes its `Buf::et` to the index,
  `CState::indexEt`), feedback or not, wasm too: kind, element type and index checked (to pass 2 where pass 1
  speculates, else to the generic `INDEX` on a cold way, whose result is a number too). `for x in xs` of such a var
  (a local or parameter) takes its next number inline the same way (`iterBuf`). `tests/opt_declbuf.wika`.
- **Checks of a buffer type, `list<T>` and `map<K, V>` inline.** A buffer type: kind and element type. A list or map
  type: one that passed it before keeps it (`typed` 1, `etype` the type's code: `C_ETYPE`), inline; any other asks the
  helper on a cold way, as before. A class: an instance of it by its `Class` pointer (`C_CLASS`), a subclass's
  through the helper. Tier 1 makes the same checks inline (`objCheck`). `tests/opt_typed.wika`.
- **Inlining's size leaves out types and comments**: a function is small enough under 600 characters of source, not
  counting the types written in it (`Fun::typeChars`) or its comments, so annotating one never stops it inlining.
- **`for x in xs`** of a list: the next element inline (tier 1 asks a helper, `H_ITER`, which any collection
  answers). A value checked to be a list before in the function (an index, a push) is checked here too, failing to
  pass 2, so the check goes out of the loop and the loop calls nothing (its transaction check goes out too);
  otherwise a branch on the kind, the helper the other way, so a map, a string or a fiber stays in this code. The
  ways past the length go straight out of the loop. Only checks (a false way into pass 2) go out of loops. nbody's
  position loop: 17.4 -> 15.3 ms natively (`tests/opt_for_in.wika`).
- **Push ends carried** (`Passes::pushEnds`, `WIKA_OPT_NOPUSHEND=1` on arm64): a loop whose one push (to a checked
  list, bytes first, made every time round) is its only effect besides stores loads the bytes' end once before
  the loop (`LISTEND`, 0 for no bytes) and carries it in a phi: each push compares it with the capacity, stores
  the byte and the new end, with no reload. A full list, or one a store made values (its bytes freed: capacity 0),
  goes out of line and reads the end again (`tests/opt_push_end.wika`). Such a push runs no code, so the
  transaction check and a check's header facts hold across it and go out of the loop (`Loop::runs`; only lists'
  lengths and bases are forgotten), and an `H_NUMCHK` result (a range's end) is a proven number, so the loop's
  bound goes out too and its counter is raw. sieve's fill: 25 -> 7 ms. On wasm (where a back-edge's `REENTER` either
  goes on untouched or leaves the frame) a checked push skips the list and transaction checks, takes the bytes
  first when told to, and is a rare safepoint: what lives across it is stored for the collector only on its call.
  fill: 27 -> 13 ms. (A plain call, such as `clock()`, had asked for a method site and, finding the push's, dropped
  all method-call feedback after it: the bench's kernel pushed unchecked, 25 ms. And cache 0, which also means none,
  went to a program's first site: on wasm, the kernel's push.) A counter's `FOFI` only `REENTER`s use is made in their rare way, not each time round (11 ms).
- **A loop that only pushes** one value from before it onto a checked list (`for i in a..n { xs.push(v) }`, its
  counter raw; nothing else in it but pure code, the poll and `REENTER`) pushes all n - i at once, as memset
  (`Passes::fillLoops`, `H_FILL`: the bytes or the values, as `l_push` would choose). The push becomes the helper's
  call and the step's value becomes n, so the loop goes round once, and a resume or `REENTER` in it sees the counter
  at n (`tests/opt_fill.wika`). sieve's fill: native 7.8 -> 0.8 ms, wasm 12 -> 0.8; the whole bench 1.63x -> ~1.35x C
  native, 2.13x -> 1.73x wasm.
- **`x.push(v)`** takes tier 1's call site for it (tier 1 records the push's method call; skipping it had cut off
  method-inlining feedback after any push). Where that cache saw only untyped lists, the list's kind and the
  transaction state are guards (the kind goes out of loops) and the append is inline, to the bytes first when v is
  `true` or `false`; the other way and the method call are out of line. sieve's fill stays at about 20 ms: each
  push reloads the end pointer the last one stored.
- **Branches threaded** (`Passes::threadBranches`, `WIKA_OPT_NOTHREAD=1`): a block of just a phi and a branch on it
  (an element read's two ways meeting, then `if xs[i]`) has each way test its own value, and a byte read tested for
  truth tests the byte (`ELEM` flags 2): `ldrb; cbnz`. sieve's loop: 37 -> 35 ms.
- The parser's proofs that a value is a number hold in the IR too (a `NUMOF` without a check), so a number the IR
  can't see is one (say `len(xs)`'s, a phi of the inline length and the builtin's result) stays one.
  `len(x)` of a list is inline in every tier.
- Calls: values live across a call to compiled code go in frame slots (callee-saved registers made fib 1.7x
  slower); helpers save live scratch registers themselves; calls in cold code save around themselves. Such a value
  is also kept in a scratch register from where it's made up to the first call (`copies()`): uses there read the
  register, the slot is written once (fib's `n` and `n - 1`: 9.1 -> 7.0 ms, C 6.1). The copy holds over positions
  in layout order, so it stops at a block entered from later in the order (a loop) or from before the value.
- arm64: an epoch check (before inlined code) loads `vm->epoch`, the epoch's address, from x28 rather than
  building it.
- An epoch check whose way on does only arithmetic on values it already has, then returns, goes
  (`quietEpochs()`): nothing there depends on what the call changed (fib's check after its second call: native
  7.0 -> 6.8 ms, wasm 9.4 -> 8.8). On wasm a call's result the parser proved a number gets no frame slot for the
  collector.
- `WIKA_OPT_IR=1` prints each optimized function's IR and its machine code, block starts marked.
- arm64: constants a loop uses are made once at the entry, numbers too (an `fmov` immediate per use takes an FP
  pipe each time round: leibniz 55 -> 47 ms, C 45; nbody 22 -> 20). A back-edge safepoint's call goes after the
  function's blocks (`Lower::later`), so the loop's way round is a load and an untaken `cbnz`.
- A slot read that is used as a number is read as one, straight into a d-register (wasm: an f64 load), and its
  checks (the number check, or only the ABSENT one where the number is proven) compare it with itself: a number is
  ordered, and a NaN goes out of line to the bit test, since a NaN may be a number. The last `types()` makes them
  (`Passes::numSlots`; strengthen()'s earlier ones must not, or they take the checks as made); `WIKA_OPT_NONUMSLOTS=1`
  turns it off on arm64. nbody: 19 -> 17.5 ms natively, 27 -> 22.7 on wasm.
- **Checks batched** (`Passes::batchChecks`, `WIKA_OPT_NOBATCH=1`): such checks in a stretch with no effects and no
  other way out are made at once at its end (`C_ORDERED`: `fcmp a, b; fccmp c, d, #V, vc; ...; b.vs`), the false
  edge going to the checks one by one, out of line, each to its own resume point; until then a value not yet
  checked meets only arithmetic, which a NaN passes through (`tests/opt_checks_batched.wika`). Before this pass,
  edges from code speculation left unreachable go (`prune()` again), and arm64 allocates d24..d31 too. nbody:
  17.5 -> 16.3 ms natively (without any of these checks: 14).
- A sampler thread marks the running function every millisecond (`vm->poll` bit 128); two samples tier it up, so a
  long loop in a function called once gets its next call optimized (`WIKA_NO_SAMPLER` turns it off).
- **OSR (on-stack replacement).** A later sample that finds the frame still in a tier-1 loop moves it into
  optimized code (`WIKA_NO_OSR` turns it off). Tier 1's back-edge safepoint, after its poll call, jumps to
  `vm->osr` if set (only that slow path pays). The OSR compile is the same parse with pass 1's entry at that loop
  (`Gen::osrLoop`): block 0 reads each location live at the loop's top from `vm->osrBuf` (`OSRLOAD`), merged with
  the way in from before the loop (an outer loop's next iteration); the code before it is dead and pruned. Its stub
  copies tier 1's homes and frame slots into the buffer, puts back the callee-saved registers tier 1 saved, drops
  tier 1's frame and falls into the prologue. The parse puts locals where tier 1 did, which each loop's signature
  (its homes, `Fun::loopSigs`) checks.
- **One OSR compile, several loops.** The same compile has ways into the function's other outermost loops too
  (`Gen::osrMore`: none around the loop asked for, and none another compile has a way into yet), so a function with
  several hot loops compiles once, not once a loop. Each loop's way in is a block of its own
  (`Block::osrEntry`, whose reads are `OSRLOAD`s), and block 0 dispatches to it on which loop the frame was in
  (`OSRLOAD` -1): natively each loop has a stub, which says which in `vm->osrBuf[0]`; on wasm the caller passes it
  as the first argument. Only loops none of which is inside another: a way into an inner loop as well as into the
  one around it would enter that one's body without passing its head. Natively this is for a frame that comes to
  a loop after another frame's compile (`tests/osr.wika` phases: two compiles before, one now); on wasm, OSR code
  that carries on in itself at each loop it reaches (`REENTER`) asked for a compile per loop (three loops: three
  compiles before, one now). If a loop's way in stops the compile, it's compiled again for the one asked for alone.
  `WIKA_OPT_OSR1=1` compiles one loop's each.
- Testing: `WIKA_HOT=2 python3 build.py test` (and `--debug`) tiers nearly everything up at its second call;
  `tests/tiers.wika` makes each guard fail. `WIKA_TIER_ASM=1` disassembles what tiering compiles, `WIKA_OPT_IR=1`
  prints the IR, `WIKA_OPT_NOSPEC=1`, `WIKA_OPT_NOHOIST=1` and `WIKA_OPT_NOINLINE=1` turn those parts off.
- Against tier 2 (bench/results.md): nbody 137 -> 21 ms (3.0x C), leibniz 70 -> 56 (1.24x), sieve 113 -> 89,
  binarytrees 319 -> 264 (0.84x C), mandelbrot 128 -> 118, fib 12.2 -> 11.1. With OSR, first runs: leibniz
  91 -> 59, nbody 60 -> 30, sieve 137 -> 106. What remains of nbody's is compile time (about 9 ms for `advance`,
  on the running thread).

Since this was written, tier 2 itself has closed part of the gap on loops over locals (bench/results.md): it takes a
loop's assigned locals to stay numbers, checks that at each back-edge and compiles again without the ones that
don't; `&&` and `||` in conditions are branches; a left operand waits in a scratch d-register; and `sqrt` is an
instruction. mandelbrot went from 3.5x to 1.3x of C, natively and in wasm. The rest of this table (nbody, sieve,
fib) is what that can't reach: it needs speculation on fields and elements, and inlining, as below.

## Why

`bench/run.wika`, best of 5, M2 Max, against clang -O2:

| Benchmark   | C (ms) | wika (ms) | vs C  | What the time goes to |
|-------------|-------:|---------:|------:|-----------------------|
| fib         |    6.1 |     12.1 |  2.0x | call overhead, boxed returns |
| leibniz     |   45   |     92   |  2.0x | number checks on each operation, loop-carried values in and out of registers |
| nbody       |    7.1 |    136   |   19x | each field access is a full inline-cache check and two dependent loads; every value is reboxed between operations |
| sieve       |   21.7 |    119   |  5.5x | double -> integer conversion and a bounds check per access; the list's header is loaded again on each access |
| mandelbrot  |  103   |    367   |  3.6x | number checks; locals are proven numbers only until the next loop head |
| maps        |    165 |    263   |  1.6x | runtime map, mostly fine |
| binarytrees |    588 |    262   |  0.4x | bump allocation beats malloc |

The single-pass compiler has reached the limits of its design:

- It emits each operation as soon as it is parsed, so it can't move a check out of a loop. Its "facts" (locals
  proven to be numbers) are dropped at every loop head, because the back-edge hasn't been seen yet.
- Each operation is compiled alone, so a value is checked again at every use.
- It has no register allocator: temporaries go through x0/x1 and stack slots.
- It doesn't inline, so a small method still costs a full call through an inline cache.

Tier 2 today re-parses a hot function with its number arguments proven, behind an entry guard. That helps fib
(14 -> 11 ms), but measured no help on leibniz (347 ms cold, 342 ms after tier 2), because the loop's own values
are what need proving. On-stack replacement wouldn't help either, for the same reason.

## Goals

- nbody, mandelbrot, leibniz and sieve within 1.5-2x of C, fib within 1.3x, both natively and in wasm.
- No semantic change. Every program behaves exactly as under tier 1, including errors, their messages and their
  stack traces.
- Hot reload, `atomic`, effects, fibers and the conservative GC keep working unchanged.
- Small. Roughly 5k lines (the compiler is 5.8k today), in files of their own.
- Compile time stays small: optimizing a 200-line function should take well under a millisecond.

## Non-goals

- Escape analysis and allocation sinking. Bump allocation already makes binarytrees faster than C.
- Integer types in the language. Numbers stay doubles. The tier may represent values it can prove are int32s as
  integers internally (see "Representations").
- Threads. They are a separate design (isolates); this tier must not make them harder.

## Architecture

```
          source text
              |
    compile.cpp (the one parser)
     /        |          \
gen_a64.h  gen_wasm.h   gen_ir.h          <- new: a third code generator
 tier 1     tier 1         |
 (+ feedback, resume points)  SSA IR + frame states
                           |
                    opt passes (opt.cpp)
                     /          \
            lower_a64.cpp    lower_wasm.cpp
           (linear scan)    (typed wasm locals; V8 allocates registers)
```

### 1. Build the IR from the same parser

`compile.cpp` is generic over its code generator: `gen_a64.h` and `gen_wasm.h` implement the same interface
(`binop`, `field`, `index`, `ldl`/`stl`, `loopBegin`, `callWindow`, ...). The optimizing tier adds a third generator,
`gen_ir.h`, that builds SSA IR instead of emitting code.

- **One parser.** The language has one definition. Writing a second parser that builds an AST would duplicate every
  rule, and the two would drift apart.
- **SSA in one pass.** The interface already describes control flow in structured form (blocks, loops, if/else),
  because wasm needs it. That is exactly what single-pass SSA construction needs (Braun et al., "Simple and
  Efficient Construction of SSA Form", 2013). Each tier-1 storage location becomes an SSA variable: x0, x1, x2, the
  frame slots and each local's home. A loop head gets incomplete phis that are sealed at the back-edge.
- **Frame states for free.** This is the main reason. Tier 1 and the IR generator see the same sequence of
  generator calls. At every call boundary, tier 1's machine state is known exactly (what is in x0, x1, x2, the slots
  and the locals), and so are the SSA values the IR generator assigned to those same locations. A guard placed
  before an operation can therefore resume tier 1 at that same operation, with the same state rebuilt. See
  "Deoptimization".

The parser's own decisions (such as `simpleOperand` and the facts) must be the same in both runs, so that the
sequences of calls match. `tiering` currently changes a few of them. Those decisions move into the generator, or
become identical in both runs, and a debug check compares the sequences.

### 2. Feedback from tier 1

The optimizer speculates from what tier 1 has seen. Most of this is already in the inline caches:

| Site | Feedback | Today |
|------|----------|-------|
| field get/set | the class header seen (class id + slot count), the slot | in the IC (`field`) |
| method call | the receiver class, the target | in the IC (`callWindow`) |
| constructor | the class, the init code | in the IC (`constructCall`) |
| arithmetic, compare | operand kinds seen: number / string / other | **new**: 1 byte per site, set on the slow path only (the fast path already implies "number") |
| index get/set | list / map / string / other; index ever not an int32 | **new**: set on the slow path |
| function | which arguments were numbers at tier-up | `rt_hot` (already) |

Feedback is keyed by source offset. Tier 1 records, for each feedback site, the offset of the token it was compiled
from, and the IR generator looks the site up when it compiles the same token. Recording only on slow paths keeps
tier 1's fast paths as they are.

### 3. The IR

- A control-flow graph of basic blocks holding SSA instructions. A vector of instructions per function, with
  operands as indices: no pointers, no per-node allocation.
- **Types** form a lattice over representations and kinds: `any` (a boxed value); `f64` (a raw double: under NaN
  boxing it is the same bits, so unboxing a number is only a check); `i32` (proven integral and in range); `bool`;
  `obj<C>` (an instance of class C with a known slot count); `list`, `str`, `map`.
- **Operations:**
  - arithmetic and compares on `f64`/`i32`, and their generic forms (which call `rt_binop`);
  - `LoadSlot` / `StoreSlot` (instance slot k), `ListLen`, `ListData`, `LoadElem` / `StoreElem`;
  - `Call` (generic, through the IC), `CallDirect` (through the stub), `CallNative`;
  - `Box` / `Unbox`, `Poll`, `Return`, `Throw`.
- **Guards** fail into deoptimization. Each carries a frame state (below):
  - `CheckNum`, `CheckInt32`, `CheckClass(obj, header)`, `CheckList`, `CheckBounds(i, len)`;
  - `CheckNotAbsent` (a slot that was never assigned);
  - `CheckEpoch` (after calls and polls; see "Invalidation").
- **Effects.** Every instruction is pure, reads memory, writes memory or is a call. Passes may move only pure
  instructions and reads across instructions that write no memory. That is enough to hoist `ListData(l)` and
  `CheckClass(bi)` out of a loop that makes no calls and doesn't write those objects' headers.

### 4. Passes, in order

Each pass is short, and each is tested against tier 1 by running the specs.

1. **Speculation.** Replace generic operations with typed ones behind guards, from feedback. A `+` site that only
   ever saw numbers becomes `CheckNum(a)`, `CheckNum(b)`, `FAdd`.
2. **Inlining.** Small top-level functions and methods (each class a call site saw, up to 4), under a size budget, up to depth 3. Never
   functions with `try`, declared effects or `atomic` in phase 1; those come later.
3. **Type propagation and check elimination.** Forward dataflow over the lattice, through phis. This removes a
   guard whose input is already proven, and a check made earlier on every path to it. It is where loop-carried
   values become `f64`: once `s = 0.0` and `s = s + f64` are proven, the phi is `f64`.
4. **Loop-invariant code motion** for pure operations and guards. A guard hoisted out of a loop deoptimizes at the
   loop's entry, with the frame state from there.
5. **Representation selection.** Choose a register class for each value: `f64` in d-registers, `i32` in
   w-registers, `any` in x-registers. Box only at uses that need `any` (stores, generic calls, deoptimization).
6. **Global value numbering and dead-code elimination.**
7. **Bounds-check elimination** for `for i in 0..len(l)` loops that don't change `l`'s length, plus a range check
   when the loop starts. This is a later phase (sieve).

### 5. Lowering

- **arm64:** linear-scan register allocation over the CFG (Poletto and Sarkar, with lifetime intervals). It uses
  x19-x25 and d8-d15 across calls, and x9-x15 and d16-d31 as scratch. The calling convention stays tier 1's (argument
  window, x0-x7, x28 = VM, x27 = tag), so tier 1 and tier 3 code call each other freely and stubs keep working.
- **wasm:** emit wasm with typed locals (`f64`, `i32`, `i64`), and let V8 allocate registers. The wins are the same:
  fewer checks, inlining and unboxed loops. On wasm, values that are boxed pointers must be in the shadow stack
  (where the GC looks) at every safepoint and call. Unboxed `f64`/`i32` values need not be, which is most of the
  win.

  How `lower_wasm.h` does it:
  - Passes 0-2 are shared (`opt_passes.h`); each SSA value is a wasm local (`f64` for NUM, `i64` for ANY, `i32` for
    a raw address), phi moves are parallel copies through the operand stack, constants are made at each use.
  - Control flow: the speculated code (everything but pass 2's generic copy, `Block::generic`) is reducible and is
    structured as Ramsey's "Beyond Relooper" (ICFP 2022) has it, from its dominator tree in reverse postorder: a loop
    header is a `loop`, a block more than one forward edge reaches goes after a `block` those edges leave, any other
    is placed where its one edge is. Pass 2 is entered at any resume point, so it goes in one `loop { br_table }`
    dispatcher on a label local: a failed guard sets the label and leaves the speculated code's outermost block.
  - GC: an ANY value live across a call or a helper is stored to a frame slot of its own where it is made (a phi:
    where its block starts); across a safepoint, only when the safepoint runs code; one made in the speculated code
    that pass 2 needs, where pass 2 is entered. Arguments are the caller's window's. NUM values never are.
  - The inline-cache sequences (fields, indexing, calls, construction, push) are `gen_wasm.h`'s. `vm->epoch`
    points at `pollEpoch` (code compiled elsewhere, a patch, can't name its address).
  - Wasm has no sampler, and a function with no parameters no call counter: with the tier on, tier 1's loops count
    their iterations in a local (`gen_wasm.h` loopCount), and 10 x HOT of them in one frame tier the function up
    for its next call.
  - try: a function with one runs its body in a `try_table`. A throw with no try open (a local holds which one is)
    goes on to the caller (the host's `lastThrown` keeps its trace); else the catch puts back what the try's record
    saved (tier 1's tryCatch) and re-enters the body at the landing, through D. What a landing reaches is in D, so
    the code after a try, which both the try's end and its catch reach, is emitted in both parts.
  - Inlining is arm64's: wasm line tables keep `Code::inl`, and `wika_where` gives a frame per inlined call, one
    per line. A stub that leads back to a body (tier 2 retired: tier 1 again) clears that body's replaced cell, or
    its prologue would send each call on through the stub, to itself.
  - OSR. On wasm the optimizing compile homes each local in a frame slot, as tier 1 does (`gen_ir.h` home()), so
    a loop's locals are where tier 1 keeps them (`Fun::loopSigs`). A tier-1 frame whose loop counter reaches
    10 x HOT, once its function has tiered up, asks for the code compiled to be entered at that loop's top
    (`H_OSR`, `compile.cpp` tierOSR, `opt.cpp` optOSR), writes the homes that cache numbers to their frame slots
    (the rest are there already) and tail-calls it, with its own frame as that code's stack pointer: `OSRLOAD`
    reads a home from there (or the argument window). The entry checks once that what the code takes to be numbers
    at the loop's top are numbers, so its loop phis are f64 locals; a failure resumes pass 2 at the loop. Not in a
    loop inside a try, an atomic block or a handler (wasm's structured try would be left), nor in a method that
    checks invariants (its record is in the frame that entered it). `WIKA_NO_OSR=1` (`opts.osr = false`) turns it
    off.
  - V8 runs a new function's code unoptimized (Liftoff) until it has run a while, then compiles it optimized, but
    only the next call gets that code: a running frame never changes. So a long loop that runs in one call, in OSR's
    code or in the optimized code's first calls, would stay in Liftoff code to the end. Each optimized back-edge
    (pass 1, where OSR could enter) carries a `REENTER`: every 64K times round it asks for that loop's OSR code and,
    if there is some, writes the frame slots' values as tier 1's frame holds them (OSR's code: into the frame it
    was entered with, so the stack stays put; other code: into its window, free between calls) and tail-calls it, a
    new call, which V8 sends to the optimized code once there is some. leibniz's first run went from 445 ms to 59
    (best 46 to 50: the OSR loop's bound is a value read at its entry, not a constant), sieve's from 301 to 135.
  - A `C_POLL` branch whose failure is cold is one load and branch, the call and the epoch check inside it.
  - In wika.wasm (one thread, memory not shared) nothing but the program's own code sets the poll bits, so a loop
    that runs no code (nothing that kills facts; only pure code, slot and element stores, `REENTER` and inner
    loops' entries) polls once before it instead of at each back-edge (`Passes::pollsOut`, `quietPolls`: a
    `C_POLL` at its `C_ENTRY`, failing to where the loop starts in the generic copy, as a hoisted guard). nbody
    17.3 -> 16.6 ms, sieve 44.9 -> 42.9. Not natively (the sampler thread sets bit 128) nor in wika-mt.wasm.
  - Tier 1 on wasm records the feedback pass 1 speculates from (field, index and call sites), as on arm64.
  - First numbers (wasm, best of 5, tier 2 against this): leibniz 194 ms to 45 (C: 45), nbody 162 to 26, sieve 243
    to 100, mandelbrot 139 to 118; fib, binarytrees and maps about the same. First runs need OSR.

## Deoptimization

A guard that fails rebuilds tier 1's state at that operation and continues in tier-1 code.

- **Resume points.** When tier 1 compiles a function, it records the pc of each speculated operation (each
  operation that has a feedback site), keyed by that operation's index in the sequence of generator calls. The IR
  generator numbers its guards the same way.
- **Frame state.** Each guard keeps, for its resume point, the SSA value of every live tier-1 location: x0, x1, x2,
  the slots below the current depth, and each local. Frame states are compressed (dead locations are dropped) and
  stored as a side table, in the style of V8's translation arrays. Keeping these values alive raises register
  pressure; liveness analysis keeps that to what the tier-1 code at the resume point still reads.
- **The deopt stub.** Each guard branches to a small exit that saves registers and calls `rt_deopt(id)`. That call
  boxes each value, builds tier 1's frame in place, sets x0/x1/x2 and jumps to the resume pc. Resizing the frame is
  allowed because the frame being rebuilt is the topmost one.
- **Inlined frames.** A guard inside an inlined callee would rebuild one tier-1 frame per inlining level. Instead,
  pass 2 inlines where pass 1 did, so the resume lands in pass 2's generic copy of the callee, in the same frame.
- **Feedback after a deopt.** Natively, each tick where checks resume pass 2 counts its failures on the way in
  (`H_DEOPT`, `tierDeopt`: pass 2's own way there doesn't). A tick that fails 4 times retires the function's code and
  its OSR code, and compiles it again at once with nothing speculated at that tick (`Tier::noSpec`: pass 1 runs that
  tick's operation generically); a call under way goes on in the code it began in. After 4 recompiles the code stays
  as it is (`tests/opt_deopt.wika`, `WIKA_OPT_NODEOPT`). A field loop whose list starts with a map every call: 17.1 to
  8.9 ms. A check hoisted to a loop's entry fails there, so the first recompile keeps that loop's checks inside it, and
  a second, if they keep failing, drops the one that does.
  A failure resumes pass 2 in the same frame. In OSR's code (a call that stays in its loop, like a
  game's main loop), natively (`Gen::reenter`), pass 2's copy of an outermost loop goes round in pass 1's again at
  its next iteration, if no reload ran and its values are numbers where pass 1 has numbers (the block before pass
  1's loop top stays unsealed until pass 2 adds that way in, and is the loop's preheader, so hoisted checks cover
  it). One failed guard then costs the rest of an iteration, not the rest of the call: 20M iterations of a field
  loop, one failure halfway, 67 to 35 ms (`tests/opt_reentry.wika`, `WIKA_OPT_NOREENTRY`). Not in an ordinary call's
  code: that way in makes what pass 1 checked before the loop unknown after it (a for-in over a list checked earlier
  then dispatches on its kind: nbody 13% slower), and the next call starts in pass 1 anyway. Not for an inner loop:
  pass 2's copy would join the loop around it, which then hoists nothing (sieve 15% slower). Two copies of a loop
  that go into each other make cycles of phis that pass one value round: `Func::redundantPhis` (Braun et al.,
  redundant phi SCCs) makes them that value. Not on wasm, whose lowering would emit the re-entered loop again in its
  dispatcher.

- **Vectors taken apart.** A check of an arithmetic operand that fails first notes what the operand was
  (`gen_ir.h guard`: a number, an f32s of 2 to 4, or anything else; `Tier::shapes`), counted at that operation's
  tick even where `mergeChecks` or a hoisted copy of the check resumes at an earlier one. A recompile where vec2f to
  vec4f were seen works on their numbers: an operand checked to be such an f32s (`C_VEC`) gives its numbers
  (`VECLANE`), each result is rounded to an f32 (`F32R`) as `elementwise` stores it, and `vec2f(x, y)`..`vec4f` of
  numbers are their numbers too. The f32s (`VECMAKE`) is made only where something keeps it: `v.x` and `v.zy` of one
  nothing else has yet read its numbers (`freshVec`), `Passes::vecPhis` takes phis of them apart (a loop's vector,
  carried round) and reads the numbers of those that go nowhere that could change them, and `Passes::sinkVecs` makes
  one used only on cold ways (a failure carrying it into pass 2) there. A field read `v.x` whose tier-1 slow path
  only ever saw vectors (`fieldSaw`: maps leave the cache empty too) is checked to be an f32s that has it (`C_VEC`
  flags 1) and read straight; a store `v.x = e` whose slow path only saw vectors is checked the same, and not in a
  transaction (`C_NOTXN`), and stores e straight, rounded to an f32 (`VECSET`): 67 to 12 ms for 4M stores, half
  `v[1] = e`'s (`tests/vec_store.wika`). Learning a vector at a tick
  doesn't count against the 4 recompiles (up to 16 more); if its checks fail 4 times again with the same shapes, the
  tick goes generic (`Tier::vecBad`). A class's `a*x + b*y + o` test on vec4f fields: 595 to 19 ms for 2M calls, no
  f32s made; rpghero's `Frustum.intersectsBox`: 804 to 33 ns a call (`tests/opt_vec.wika`). On wasm, which has no
  deopt feedback, the shapes come from tier 1 (below), and a failed `C_VEC` goes on in pass 2: a vec3f step and
  length in a loop, 387 to 150 ms for 2M calls.

- **Instances that go nowhere.** A construction `C(args)` whose cache in tier 1 saw class C (it is filled only for a
  class with no collection fields to make, and an init that takes the arguments as given: `ctorSites`) is inlined
  (`inlineConstruct`): a check of the class by its id (`C_CLASS`: a class object belongs to its isolate, its id to
  them all), a new instance with every slot `ABSENT` (`NEWINST`, `rt_newinst`), then init's body with self = it, the
  instance the result. Pass 2 does the same behind a test of the class, else constructs; the instance is carried
  across init in a variable of its own (`NEWV`), as a failure in init resumes pass 2 in its copy. A field read of it
  whose cache never held a class (a field only its default) reads its class's slot. `Passes::scalarize` then takes
  apart a `NEWINST` that goes nowhere: on the ways that run, all that uses it reads or sets its slots or checks its
  header (the one it was made with). Each slot becomes values, the last set before a read or `ABSENT` (a phi where
  ways meet, as SSA construction makes them), its header checks go, and a copy is made only on cold ways that take
  it (a failure carrying it into pass 2), with its slots as they are there (`sinkVecs`' way). One that goes
  somewhere (returned, kept, passed, compared, a phi on the ways that run) is made as before, without the generic
  construction. `P(a, b).dot(P(b, a))` with a default field read: 47 to 12 ms for 2M calls, no allocation
  (`tests/opt_escape.wika`, `tests/specs/escape.wika`: `expect allocs` of a hot function).

- **Tier 1's feedback, before any deopt.** Tier 1's slow path for `+ - * /` and `< <= > >=` (natively and on
  wasm; not in patches, which have no tier 2) passes rt_binop an inline cache for its site, whose `icSaw` byte notes
  its operands' shapes as `Tier::shapes` keeps them (`arithSite`, `Fun::arithSites` in parse order; `gen_ir.h
  arithFed`). A cache's index, not a pointer, so code that a patch moves elsewhere still names it. The first compile then takes vectors apart
  where tier 1 saw them, and doesn't check an operand to be a number where tier 1 saw something else there (a string
  joined, a list compared): no recompile learns either one check at a time. A field read's slow path also notes
  what it saw (`fieldSaw`) and the declared default it returned for a field never assigned (`fieldDefault`: a
  number, bool or nil, by instance header), and the optimizing tier reads such a slot's `ABSENT` as that default, not
  a failure: each new instance of `class B { var made = 0 }` had deopted `self.made + 1` until it was assigned.
  `-v` names each deopt's line. rpghero's `bench_render`: 73 recompiles to 21; `std/mesh`'s `meshlets`: 4 to 0
  (`tests/opt_feedback.wika`).

Precise deoptimization at the failing operation means nothing runs twice. Effects that happened before the guard
stay done, and tier 1 carries on from the exact operation.

## Invalidation

Speculation also relies on facts about other code: which function a name calls (inlined bodies) and the classes'
layouts. Those can change only at a hot reload, which happens only at a safepoint (a poll, or inside a call).

- A global **epoch** counter in the VM block is incremented by every reload that changes a function, a class or
  an arity.
- Optimized code reads the epoch after each call and each poll that could have reloaded (one `ldr`, a `cmp` and a
  `b.ne`), and deoptimizes if it changed. A frame suspended in a fiber does the same when it resumes, because
  `yield` is a call.
- The reload also repoints the stubs of invalidated functions at tier 1 (as reloads already do for tier 2), so new
  calls never enter stale code.

Compared with patching return addresses (V8's lazy deoptimization), this costs a few instructions per call. In
exchange, the code is easy to reason about, fibers need no special case, and wasm works the same way (where
return addresses can't be patched at all).

## Interactions

- **Transactions.** Inside a function, `vm.txn` changes only in its own `atomic` blocks: a callee that opens one
  closes it before returning. So one check on entry decides whether stores may go straight to memory, and inside
  `atomic` blocks stores always go through the journal. Today every inline store loads `vm.txn`.
- **Effects.** Inlining a function with declared effects keeps its `vm.allowed` save and restore, so nothing
  changes. Phase 1 doesn't inline such functions.
- **GC.** Marking is conservative over the stack and registers (d8-d15 included, through `setjmp`). Optimized code
  may therefore keep raw doubles and pointers anywhere, with no stack maps. There is one rule: a derived pointer
  (such as `ListData(l)` or a slot address) must not outlive its base. The IR keeps the base alive while a derived
  value has uses.
- **Lists that grow** move their storage. `ListData` reads memory, so a store to the list or any call
  invalidates it, and LICM hoists it only out of loops that do neither.
- **Errors and stack traces.** A runtime error raised in optimized code must report the same line as tier 1. Each
  call site and each helper call records its source line (as tier 1's `lines` table already does), and inlined
  frames add their callers to the trace.
- **Tests and tooling.** `wika --asm` prints optimized code too. `wika -v` logs optimizations, deopts with reasons,
  and invalidations.

## Phases

Each phase lands on its own and keeps every suite passing on native, wasm and debug/ASan builds.

1. **IR generator and lowering, no speculation (about 2k lines).**
   - `gen_ir.h`, the IR, SSA construction, the arm64 lowering with linear scan, and the wasm lowering.
   - Replaces today's tier 2 (its entry guard becomes `CheckNum` on parameters).
   - Test mode `--opt-all`: optimize every function at its first call, then run every spec and example and compare
     with tier 1.
   - Exit: all specs pass under `--opt-all`; fib no slower than today.
2. **Feedback, speculation, deoptimization, type propagation, LICM (about 1.5k).**
   - Exit: leibniz and mandelbrot within 1.5x of C. nbody within 4x, which needs field speculation and hoisted
     class checks.
   - Test: a deopt-stress mode where a seeded random choice fails 1 guard in N, so that every resume point is
     exercised by the specs and the fuzzer. Done (natively): `WIKA_DEOPT_STRESS=N[,seed]` puts an `H_STRESS` call and
     a branch on each check whose failure resumes the generic copy (kind, header, number, bits, bounds, entry, poll
     and epoch checks; not a branch of the program's own), on the way it goes on, failing to the same resume point
     (`Passes::stressGuards`). The suite runs `tests/opt_*.wika` so, with two seeds (`runner_stress`); the whole
     suite (`WIKA_HOT=2`, N from 2 to 50), ASan's, and both fuzzers passed under it, thousands of resumes a test.
3. **Inlining with multi-frame deoptimization, and epoch invalidation (about 1k).**
   - Exit: nbody within 2x of C (`advance` inlines no calls, but `energy` calls `sqrt`). The hot-reload suite passes
     under `--opt-all`.
   - Done without multi-frame deoptimization: pass 2 inlines where pass 1 did, so a guard in inlined code resumes
     in pass 2's copy of the callee, after its side effects, and a callee's loops inline too (their polls resume
     there; no OSR into them, nor REENTER: `Loop::ord` -1). Calls of three small looping functions (a sum over a
     list, a count, a search) in a loop: 445 ms to 345 ms. On a loop of
     small calls (`sqrt(sq(x) + sq(y))`, a lerp, a dot product of two instances' fields), inlining took 47 ms to
     9.7 ms; on one of monomorphic method calls (`p.dot(q) + q.len2()`), 235 ms to 6 ms.
4. **Integer representation and bounds-check elimination.**
   - Exit: sieve within 2x of C. Measured since: this is the wrong lever for sieve. Its loop is bound by memory, and
     wika's list holds 8-byte values where C's holds bytes: clang -O2 on the same loop over 8-byte NaN-boxed
     elements takes ~45-60 ms (double or integer index alike), wika ~75 ms, C on bytes ~20 ms. Lists of booleans
     now hold bytes (above): 77 ms, 3.6x. The rest is this phase's: integer indices and fewer checks per access.
5. **Later:**
   - fields read and written inline in the instance, one load instead of two: done (Clean-up, above);
   - polymorphic inline caches (2-4 classes) with matching speculation: done, fields and method calls (above);
   - optimizing inside `atomic`;
   - deopt feedback on wasm (natively: done, above).

## Risks

- **The two runs must emit the same sequence of generator calls.** A mismatch silently breaks deoptimization.
  Mitigation: in debug builds, a hash of the sequence is recorded at tier 1 and checked at optimization, and any
  difference fails the compile.
- **Frame states make code bigger.** V8-style compression keeps the side tables small; the guard exits themselves
  are 2 instructions each.
- **Wasm.** V8 already optimizes wika's wasm. The tier's wins there are the checks it removes and the unboxing,
  which V8 can't do because it doesn't know wika's types. If phase 2 shows no gain on wasm, the wasm lowering can be
  dropped, and wasm keeps tier 1 with V8 doing the optimizing.
- **Effort.** About 5k lines over four phases. Phases 1 and 2 hold most of the risk and most of the benefit.
