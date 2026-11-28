# Reloads compiled by a server

Goal: a client (a browser page, a Worker, a native app) hot-reloads without having the `.fut` sources. A server that
has them compiles each change and sends the client what to install.

## Step 1: the same compile gives the same bytes (done)

`twoheap.mjs` runs the same sequence of compiles in two fut.wasm instances. The client runs each step's top level, so
its heap, caches and collections differ. The server only compiles. At every step their modules must be byte for byte
the same, and so must the runtime state the compiles wrote (`fut_state`: symbols, globals, constants, inline caches,
the image's objects, type and effect tables, expect sites, shared cells, GPU translations, the function table's
bookkeeping). Each table has a walk (`symbolsState` and so on) that saves it as bytes; step 2 will load from them.

```
node tools/wasm-reloc/twoheap.mjs tools/wasm-reloc/cases/step*.fut   # also in python3 build.py test --wasm
```

Three things made the client's code depend on what it had run, and all are fixed:

- **The image's pages.** Compiled code points at objects the compiler makes (string constants, functions, classes),
  which live in the image heap. It took its pages from the same pool as the program's heap, so a new page's address
  depended on how many the program had taken. The image now takes pages from the top of the region down
  (`src/gc.cpp`, `imageLow`).
- **The try_call table slot.** fut.js grew the function table by one slot the first time an isolate's error had to be
  caught, outside the compiler's slot accounting, which shifted every slot after the next 64-slot growth. It is now
  made at startup (`web/fut.js`).
- **Addresses from malloc.** A replaced body's cell (`src/wasm.cpp`, `newCell`) and an extern's call record
  (`src/rt.cpp`, `ffiThunk`) are written into the code. Both came from malloc, which the running program shares, and
  now come from static arenas. The test's last step adds 4300 bodies, more than the old 4096-cell block held. Externs
  aren't tested, since that needs a JS module behind them.

The server must retire the top-level code of each step as the client does (`fut.step(file, run)` does both): free
slots are reused, last freed first.

What the program writes into those tables at run time is left out: inline cache contents, a class's cached init,
and its layout, which `rt_setf` grows for an open class. Compiled code never reads a layout (field slots come from the
inline caches), so a patch has to add the declared fields to the client's layout, not replace it.

Still off on a patched client: tier 2, which compiles while the program runs, into the image (it would need its own
area), and the live REPL.

## Step 2: what a patch carries (next)

Module bytes are not enough. A compile also changes runtime state that the code relies on: the image's new objects
(their bytes), symbols, globals, classes and their method tables, inline caches, type descriptions, the stubs to
repoint, and the reload's bookkeeping (what changed, which var initializers run, `reload()`). Step 2 records those
changes as data, so a client without the compiler can apply them, and checks a patched client against one that
compiled the sources.
