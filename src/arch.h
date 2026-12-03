// The machine's half of the native runtime, which jit.cpp (executable memory, line tables, fibers, child processes)
// calls: how this machine's code switches stacks, enters a try's handler, branches and calls, and the small pieces of
// code the runtime installs (trampolines, thunks, stubs). arch_a64.cpp is arm64's; on another machine it compiles to
// nothing.
#pragma once
#include "wika.h"

// A try's record: tier 1 writes its ten words in the frame and links it into vm->handler; a throw enters its handler
// (arch::enterHandler). txn: transactions open at its entry; allowed, hstack, who: the effect state there (effects.cpp)
struct Handler { Handler* prev; void *sp, *fp, *limit, *pc; uint64_t txn, allowed; V hstack; uint64_t who, inv; };

void jitWrite(CodeUnit* p, const void* src, size_t units);  // into JIT memory, visible to instruction fetch at once
V ffiCall(Ext* e, const volatile V* args);                  // an extern fn's call, its arguments e->n values

namespace arch {
constexpr size_t STUB = STUB_UNITS;  // a stub's units (wika.h)
#if __x86_64__
constexpr const char* UNIT = "  .byte 0x%02x\n";  // --asm: a unit of code, for the assembler
#else
constexpr const char* UNIT = "  .inst 0x%08x\n";
#endif
extern CodeUnit* trapCode;  // where a stub with no body yet leads (an undefined function)
void init();                // after the JIT's memory is mapped: the trampolines, thunks and helpers the machine needs

// Jump into a try's handler in its frame: restore sp, the frame pointer and the pinned registers, and hand it v.
void enterHandler(Handler*, V v, VM*);
// Save the callee-saved registers on this stack, store sp in *save, switch to `to` and restore what was saved there.
void swap(void** save, void* to);
// A swap frame at the top of a fresh stack that "returns" to entry, its frame pointer null (that ends frame walks).
void* swapFrame(uintptr_t* top, void (*entry)());
uintptr_t* swapFp(void* sp);  // the frame pointer saved in a suspended stack's swap frame

CodeUnit* stubTarget(CodeUnit* stub);  // where a stub branches
// The direct call at site (its instruction `ins`, not yet installed) aimed at `to`
void linkCall(Word* ins, CodeUnit* site, const CodeUnit* to);
void relinkCall(CodeUnit* site, const CodeUnit* to);  // the same, installed: rewritten if it aims elsewhere
void fillTrap(CodeUnit* p, size_t bytes);             // freed code: anything that still jumps there traps loudly
}  // namespace arch
