# The compiler

DeviOS has its own C and C++ compiler, written from scratch in `compiler/`, with its own assembler, linker and archiver beside it. Everything
DeviOS is made of can be compiled by it, the compiler too. This document is for people who use it on the PC or in DeviOS and for people who
want to change it. The C it takes is in [c-dialect.md](c-dialect.md), C++ in [cxx.md](cxx.md); [the compiler's readme](../compiler/README.md)
has the table of its files.

## The programs

| | On the PC | In DeviOS |
|---|---|---|
| C and C++ compiler | `compiler/hostcc` (`make compiler/hostcc`), `compiler/c++` (a script that compiles and links C++) | `/usr/bin/cc`, `/usr/bin/c++` (one program, `compiler/cc64.bin`) |
| Assembler, nasm's language | `compiler/hostas` (`make hostas`) | `/usr/bin/as` |
| Linker, GNU ld's | `compiler/hostld` (`make hostld`) | `/usr/bin/ld` |
| Archiver, GNU ar's | `compiler/hostar` (`make hostar`) | `/usr/bin/ar` |
| Headers | `compiler/include/` | `/usr/lib/cc/include/` |

On the PC these are built by gcc and run against the PC's C library (`compiler/host_runtime.c`, `compiler/asld_host.c`). In DeviOS the same
sources are static programs on DeviOS's Linux system calls (`compiler/runtime.c`). Both write the same bytes for the same input.

In DeviOS the package `devtools` carries the compiler, the assembler, the linker and the headers. To link programs against the C library you
also need `musl-dev` (`pkg install musl-dev`); `zlib-dev` adds zlib ([ports.md](ports.md)).

## Using it

**On the PC**, hostcc only compiles: one source, one object.

```bash
make compiler/hostcc
compiler/hostcc -O2 -c hello.c -o hello.o
make KCC=hostcc kernel/kernel.bin                 # the kernel's C compiled by DeviOS's compiler
make ASM=$PWD/compiler/hostas LD=$PWD/compiler/hostld kernel/kernel.bin    # assembled and linked by DeviOS's tools
```

`make KCC=hostcc` builds hostcc first and remembers the choice in `kernel/.kcc`, so switching back rebuilds the kernel's objects. hostcc caps
itself at 4 GB of memory and 300 seconds of processor time, so that a compiler bug that loops fails fast.

**In DeviOS**, `cc` also links, the way gcc does:

```bash
cc hello.c -o hello                  # compile and link with musl
cc -O2 -c a.c b.c                    # a.o and b.o
cc main.c util.o -lz -o prog         # sources, objects and libraries in one go
c++ hello.cpp -o hello               # C++, with DeviOS's C++ library
```

For more than one source, or a link, `cc` runs itself once per source (`cc -c SRC -o /tmp/cc-PID-N.o`) and then the linker that lies next
to it:

    ld -static /usr/lib/crt1.o /usr/lib/crti.o FILES... -L/usr/lib [/usr/lib/cc/libcxx.a --eh-frame-hdr] -lc /usr/lib/crtn.o -o OUT

- `-l`, `-L`, `-z`, `-e`, `-Xlinker X` and every piece of `-Wl,a,b` go to ld in their order among the files.
- `-nostartfiles` leaves out the crt files, `-nodefaultlibs` the `-lc`, `-nostdlib` both.
- `-shared`, `-pie` and `-r` are errors: DeviOS's programs are static.
- A C++ source, `-x c++`, the name `c++`, or `-lstdc++` adds the C++ library. `-lstdc++`, `-lc++`, `-lsupc++`, `-lgcc` and their like
  mean that library and are taken out.
- Without `/usr/lib/crt1.o` the link stops and says `pkg install musl-dev`.
- `cc -c dir/x.c` writes `x.o`. Without `-o` a link writes `a.out`.

All other options are in [c-dialect.md](c-dialect.md).

## How a source becomes an object

    text --pp.c, pp_dir.c--> pp-tokens --lex.c--> Token[] --parse64*.c--> typed tree (cc.h, cc64.h) --+--x64*.c (-O0)----------+--> elf64.c --> .o
                                                     \--cxx_*.c: C++'s tree --cxx_lower.c--> C's tree  \--opt_*.c (-O1, -O2)----/

1. **The driver** (`main.c` in DeviOS, `hostcc.c` on the PC) reads the command line and the file and calls `lex()`, `parse()` and
   `codegen_obj()`. Only these two files differ between the PC and DeviOS.
2. **The preprocessor** (`pp.c`, `pp_dir.c`) splits the file into pp-tokens, carries out the directives and expands macros with Prosser's
   hideset algorithm. Every token keeps its file and line. `cc -E` writes the tokens out as text (`cc_preprocess()`).
3. **The lexer** (`lex.c`) turns them into the parser's tokens: keywords, literal values (`lex.h`), operators. It also holds the error buffer:
   messages are collected in `cc_errmsg` in gcc's form, and the driver prints them.
4. **The parser** (`parse64*.c`) reads the tokens once, front to back, and does the semantic work on the way: scopes, typedefs, the layout of
   structs, unions and enums, the type of every expression, every implicit conversion as an explicit `N_cast` node, scaled pointer arithmetic,
   folded `sizeof` and constants, initializers flattened into (offset, type, value) items. `cc64.h` describes the tree. The first error stops
   the parser. A C++ file goes to `cx_unit()` instead; it lowers its own tree to C's nodes ([cxx.md](cxx.md)).
5. **The code generators** take one function after the other. At `-O1` and `-O2` `opt_func()` tries first ([optimizer.md](optimizer.md));
   a function it does not handle is compiled whole by the plain generator in `x64*.c`. `-O0` uses only the plain one.
6. **The object writer** (`elf64.c`) lays out the ELF64 object: sections in the order they were made, an empty `.note.GNU-stack`, the
   relocations, the symbols. The output depends only on the input, never on addresses or the clock.

### The plain generator (`x64.c`, `x64_expr.c`, `x64_enc.c`)

An accumulator machine: every expression leaves its value in rax (rdx:rax for 128 bits; a floating value travels in rax as its bit
pattern and is computed in xmm0 and xmm1), a binary operator keeps its right operand on the stack. The frame pointer is kept, locals live at fixed offsets below rbp, rsp is 16-byte aligned at
every call, no red zone is used. Calls use `R_X86_64_PLT32`, globals and strings rip-relative `R_X86_64_PC32`, pointers in data
`R_X86_64_64`. It emits what gcc `-O0` emits: every non-inline function and every file-scope object, a `static inline` function only when
something refers to it.

This generator is the reference: it is simple, and every construct the language has works in it. VLAs, `alloca`, thread-local objects,
floating point, register variables in asm and over-aligned locals are only in this generator.

### The parts beside it

| File | What it does |
|---|---|
| `codegen.c` | the AT&T encoder for inline asm: one instruction in, its bytes out; the list of instructions is at its top |
| `gas.c`, `gas_out.c` | the AT&T assembler for `.s` and `.S` files and file-scope asm, with GNU as's branch relaxation and NOP patterns ([assembler-linker.md](assembler-linker.md)) |
| `fpconst.c` | IEEE 754 arithmetic with integers only: floating constants, correctly rounded, and their folding. The compiler itself uses no floating point, so that it builds with the kernel's flags |
| `ehframe.c` | `.eh_frame` and `.gcc_except_table`, the unwinder's tables, for both code generators |
| `runtime.c`, `rt.h` | the start and the system calls of every toolchain program built without a C library. `runtime.c` is the only file that knows the system-call ABI |
| `util.c` | strings, memory, growing arrays, 64-bit division and 128-bit products |

### Sections for live patches

With `-ffunction-sections` and `-fdata-sections` every function and object gets a section of its own with gcc's names (`.text.NAME`,
`.data.NAME`, `.bss.NAME`, `.rodata.NAME`; a static local is `NAME.N`, numbered across the file as gcc does). Then the compiler also writes
`.note.dvlayout`, which describes the layout of every struct, union and enum the file uses. The kernel's core is built this way: the build tool
compares two builds' objects function by function and their types through that note, and makes a live patch of the difference
([small-core.md](small-core.md), [core-swap.md](core-swap.md)). The format is described in the header of `x64.c` and at the end of
`parse64_decl.c`. Without these options every object is byte for byte what it would be without this feature.

## Changing it

- **Read `cc.h` and `cc64.h` first:** the tokens, the types, the tree, and what the parts call of each other. A private header (`x64.h`,
  `parse64_int.h`, `opt.h`, ...) holds what the files of one part share.
- **A new file** goes into `CC_FILES` (C, the code generators) or `CXX_FILES` (C++) in the Makefile. `build.dv` reads the same lists, so the
  build inside DeviOS picks it up too. `as_*.c`, `ld_*.c` and `ar_*.c` are found by their names.
- **Write it in the dialect,** freestanding: no C library, memory from `heap_alloc` only. Many files keep to a plainer part of the dialect
  so that an older compiler can still build them ([c-dialect.md](c-dialect.md), the last section).
- **Never wrong code.** What the compiler does not handle must be an error with a place (`err_tok()`, `cc_error()`, `xerr()`), not a guess.
- **Check the fixed point:** the compiler compiled by itself must give the same compiler again. `build.dv` builds it twice for that
  reason ([selfbuild.md](selfbuild.md)).
- **Check that nothing else moved:** the kernel's objects compiled by the new hostcc should be byte for byte the ones of the old one, unless
  you meant to change the code.

## Limits

- Only x86-64 and only ELF64 objects. The programs it builds are static; there are no shared libraries and no position-independent code.
- `-O0` code is nearly twice the size of gcc `-O2`'s. The optimizer brings it close to that in size; in speed it is somewhat behind
  ([optimizer.md](optimizer.md)).
- The compiler keeps all its memory until it exits. A C file needs little; a C++ file with much of the standard library can need several GB.
