# The optimizer

`-O1` and `-O2` of DeviOS's compiler go through an optimizing back end of its own: a small intermediate code with virtual registers,
a few classic passes, a linear-scan register allocator and its own x86-64 encoder. This document is for people who want to know what it does
to their code, or who want to change it. How the rest of the compiler works is in [compiler.md](compiler.md).

## Using it

| Option | What you get |
|---|---|
| `-O0` | no optimizer: the plain code generator alone |
| `-O`, `-O1`, `-Os`, `-Oz`, `-Og` | level 1 |
| `-O2`, `-O3` | level 2: more inlining, and functions and loop heads aligned to 16 bytes with multi-byte NOPs |

`-Os` is exactly `-O1`. Both levels run the same passes; they differ in how much they inline and in alignment.

The optimizer never changes what a program does. A function it cannot handle is handed back before a single byte is written, and the
plain `-O0` generator compiles that function instead. So every construct in [c-dialect.md](c-dialect.md) works at every level; some of them
are just not optimized.

**What goes to the plain generator**, the whole function:

- variadic definitions, struct return values, parameters of more than 8 bytes, struct arguments and parameters, structs passed in two registers;
- floating point anywhere in the function (a floating value, a parameter, a result, a struct that holds one);
- 128-bit values, bit-fields, `_Bool` conversions, GNU case ranges, statement expressions (in C), compound literals at block scope,
  intrinsics such as `__builtin_ctz` or `__builtin_bswap32`, atomics that return the old or new value;
- thread-local objects, register variables used in asm, unusual asm constraints;
- locals aligned to more than 16 bytes, VLAs and `alloca`.

C++ functions with landing pads for exceptions do go through the optimizer.

## How it works

`x64.c`'s `gen_func()` hands each function to `opt_func()` first (`opt_lower.c`). The steps:

1. **Lowering** (`opt_lower.c`, `opt_low_expr.c`, `opt_ir.c`): the typed tree becomes blocks of instructions, each block ending in exactly
   one terminator (jump, conditional branch, return, switch).
   - Locals whose address is never taken (and that are not volatile and not aggregates) become virtual registers; the rest get frame slots.
   - Expressions use x86 addressing directly (base + index * scale + displacement, a symbol, a slot), immediates, and fold constants as they go.
   - Conditions become compare-and-branch. Loops are rotated: the test sits at the bottom, guarded once at the top.
   - `switch` becomes a jump table when the cases are dense, else a binary search.
   - Multiplication and division by constants become shifts, `lea` and multiplications by the inverse.
   - **Inlining:** calls of `static inline` functions and of small functions of the same file (not weak, without asm) are lowered in place.
     The size limits count the callee's tree nodes, and are larger inside loops and at `-O2`. A function with landing pads is not inlined;
     a function without them is, and its calls take over the landing pad of the place.
2. **Passes** (`opt_pass.c`, `opt_mem.c`, `opt_loop.c`), up to six rounds, until a round changes nothing:

   | Pass | What it does |
   |---|---|
   | jump threading, constant threading | a branch to a branch goes straight on; a branch on a value known on that path is decided |
   | block merging | a block with one way in joins the one before it |
   | copy propagation, simplification | copies are used directly; algebra on constants and identities |
   | local common subexpressions | value numbering in a block, loads included until a store or a call |
   | address folding | address arithmetic folded into the loads, stores and immediates that use it |
   | dead code | instructions whose results nobody uses |
   | extension elimination | sign and zero extensions that known bits or demanded bits make useless |
   | byte combining | single bytes loaded or stored next to each other become one wider access (and a `bswap`) |
   | scalar replacement | a small struct whose address does not escape is split into its members |
   | loop-invariant code motion | computations that do not change in a loop move in front of it (with dominators) |
   | counter widening | 32-bit loop counters used as indexes become 64-bit ones |
   | copy coalescing, post-increment | a register-to-register copy is folded into the instruction that computes the value; `p++` after a use is folded |
   | one induction variable | a loop's pointers and counters that step together share one register |

3. **Register allocation** (`opt_ra.c`): liveness by the usual backward iteration, dead definitions removed, live intervals with holes, then
   linear scan with interval splitting (after Wimmer and Franz). A register free for the whole interval is taken first, preferring hints
   (the previous piece's register, a copy partner's, argument and result registers); otherwise the interval is split where the register
   becomes busy, or the register whose next use is furthest away is taken from its holder. Splits go to block starts of the lowest loop depth,
   so moves stay out of loops. Calls, asm, division, variable shifts and `rep movs` block the registers they destroy. Moves where the two ends of
   an edge disagree go on the edge (critical edges get a new block).
4. **Emission** (`opt_emit.c`): every operand may be a register or a frame slot. r11 is the scratch register and is never allocated; when a
   second one is needed, a register the instruction does not use is borrowed with push and pop. The frame is `push rbp; mov rbp, rsp`, the
   callee-saved registers in use, `sub rsp, N`, with one shared epilogue. A compare is fused with the flags of the arithmetic before it.
   Code goes to a private buffer first; branches are laid out afterwards with the shortest encoding that reaches, repeated until stable. Only
   then are the bytes, relocations and jump tables written, so a function that fails here leaves nothing behind.

C++ exceptions: a call with a landing pad ends its block (`I_CALL` has the return block and the pad), and `I_EHPAD` starts the pad. So every
pass sees the real flow, and whatever lives into a pad is in a callee-saved register or in memory. Both code generators report each call and
frame to `ehframe.c` for the unwinder's tables.

## Changing it

- `opt.h` describes the intermediate code: the opcodes, operands (`OMem` is x86 addressing), blocks and the conventions for values
  (a 1- or 2-byte value is extended to 32 bits by its signedness, a 4-byte value is valid in the low 32 bits, an 8-byte value uses all 64).
- A tree node or field the optimizer does not know must make it give up: `opt_ast_check()` looks over a function before anything happens,
  and `ofail(node, "why")` gives up during lowering. Never guess.
- `opt_debug` (in `opt_lower.c`) set to 1 prints the intermediate code after each stage and the reason for every function that went back to
  the plain generator.
- The optimizer's files keep to the plain part of the dialect, so that an older compiler builds them.
- Compare with the plain generator: a program must print the same at `-O0`, `-O1` and `-O2`, and the compiler compiled at `-O1` and `-O2`
  must still compile itself to the same bytes.

## Limits

- Its code is close to gcc `-O2`'s in size and somewhat slower. The weakest spot is a value that lives through a loop without being used in
  it: the allocator may reload it on the loop's back edge.
- No vectorizing, no loop unrolling, no floating point, no 128-bit arithmetic: those functions are compiled by the plain generator.
- Liveness is recomputed often, which makes `-O1` about three times slower to compile than `-O0`.
