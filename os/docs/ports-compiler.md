# What the compiler learned for the ports

Compiling musl, Python and git unchanged ([ports.md](ports.md)) needed a lot that DeviOS's own C never used: floating point, an assembler
for `.s` files, symbol aliases, thread-local storage, VLAs and more. This document says how those parts of the compiler work, for people who
work on it or who port the next program. The complete list of what the compiler takes is [c-dialect.md](c-dialect.md).

The rule for all of it: the kernel and DeviOS's other programs do not use these features, so their objects stay byte for byte what they were.
Whatever is still missing is an error with a place, never a silent guess.

## Floating point

- **Types:** `float` (4 bytes) and `double` (8). `long double` is `double` under `-mlong-double-64`, which hostcc, DeviOS's `cc` and every
  port use. Without that option it may only be declared. `_Complex` is an error.
- **No floating point in the compiler itself.** `compiler/fpconst.c` does IEEE 754 binary32 and binary64 with integers only: it parses
  constants correctly rounded (subnormals and overflow to infinity included) and folds `+ - * /`, comparisons, `!`, `?:` and every conversion,
  with gcc's results also for the signs of NaNs and out-of-range casts. So `static const double x = 1/DBL_EPSILON;` and `(int)1.5` in an
  array size work, and the compiler still builds with the kernel's `-mgeneral-regs-only`.
- **Code** (`x64.c`, `x64_expr.c`): a floating value travels in rax as its bit pattern, the arithmetic is done in xmm0 and xmm1 with SSE2
  (`addsd`, `ucomisd` with the parity flag for comparisons that are right for NaN, `cvtsi2sd`, `cvttsd2si`, gcc's sequences for unsigned 64-bit
  conversions, a sign flip for unary `-`). Functions with floating values go to this plain generator also at `-O1` and `-O2`.
- **ABI:** arguments in xmm0-7 and then on the stack, results in xmm0; structs by the System V eightbyte classes (all-float eightbytes in xmm
  registers, mixed ones in general registers, more than 16 bytes in memory); `%al` set for variadic and unprototyped calls; `float` promoted
  to `double` there; variadic definitions save xmm0-7, and `va_arg(ap, double)` reads them by `fp_offset`.
- **`-mgeneral-regs-only`, `-mno-sse`:** a floating value is an error and no xmm register is touched.

**musl with `-mlong-double-64`** needs two changes, both in `ports/musl/`: the x86-64 `bits/float.h` hard-codes the 80-bit `LDBL_*` values,
so `overlay/` replaces it with the `double` ones (musl's libm and printf then take their `LDBL_MANT_DIG == 53` paths); and `src/math/x86_64`
is left out, because its files are x87 code and use the `"x"` asm constraint. musl then builds its generic C versions.

## The AT&T assembler (`gas.c`, `gas_out.c`)

`cc -c x.s`, `cc -c x.S` (preprocessed first, with `__ASSEMBLER__` defined and `-D`, `-U`, `-I`, `-include` as for C) and every file-scope
`__asm__("...")` in a C file go through an assembler inside the compiler. In C, every asm statement is a unit of its own, and the C file's
symbols can be named in it (`call _start_c`, `.globl` and `.type` on C names).

- A unit is read into items: bytes with fixups, branches, alignments and label marks. At its end it is laid out as GNU as does it: a `jmp`
  or `jCC` to a non-weak label of the same section starts short and grows to the near form while its target is out of reach; alignment in
  code is filled with GNU as's NOP patterns. Then label differences within a section become constants, everything else a relocation, picked
  as GNU as picks it (PLT32, PC32, 32, 32S, 64, PC64, TPOFF32, GOTTPOFF, GOTPCRELX).
- Instructions are encoded by the same encoder as inline asm (`codegen.c`); while it works, the assembler's own expression parser reads its
  displacements and immediates, so they may be symbolic. A symbolic value always takes the 32-bit form.
- The supported directives are listed in [assembler-linker.md](assembler-linker.md) and at the top of `gas.c`.

## Symbols

- **`alias("target")`**, alone or with `weak`, on functions and objects: the new symbol gets the target's section, offset, type and size, as
  gcc's `.set` does. The target must be defined in the same file.
- **`visibility(...)`** sets the ELF `st_other` bits, also on `extern` declarations. `#pragma GCC visibility` is ignored.
- **Asm labels**, `int f(int) __asm__("name");`, on functions and objects, at file scope and on block-scope `extern` and `static`: the symbol
  in the object is `name`.
- **Register variables**, `register long r10 __asm__("r10");`: an `"r"` or `"q"` operand that names one is put in that register. musl's
  system call wrappers need r10, r8 and r9 this way. rbx and r12-r15 are saved around such an asm.

## Thread-local storage

`_Thread_local` and `__thread` objects at file scope, as `static` locals and `extern`: initialized ones go to `.tdata`, zeroed ones to
`.tbss`, with symbol type `STT_TLS` and the offset in the section as the value. Every access is local-exec, `mov %fs:0,%rax; lea
sym@tpoff(%rax),%rax`, also for `extern` objects. That is right for static programs, where musl sets `%fs` itself. `&tls_object` in a static
initializer is an error. The linker relaxes initial-exec accesses from assembly to local-exec ([ports-linker.md](ports-linker.md)).

## The rest

| Feature | How |
|---|---|
| Wide and prefixed literals | `L` is `int`, `u` `unsigned short` (UTF-16 with surrogate pairs), `U` `unsigned int`, `u8` `char`. The source is UTF-8. Adjacent literals are joined in the lexer. Wide strings in `.rodata` are aligned to their unit |
| VLAs | the stack pointer is saved before a block's first VLA and given back at its end and at `break` or `continue` out of it, as in gcc, so a VLA in a loop does not grow the stack. `goto` out of the block keeps the storage until the function returns. Such functions use the plain generator |
| `__builtin_alloca` | 16-byte aligned, given back when the function returns, works inside an argument list |
| `offsetof` the old way | `(size_t)&((T *)0)->m` and the `(char *)` difference form fold to integer constants, with member chains and constant indexes. Only addresses built on an integer constant fold |
| `va_arg` of structs, unions, `__int128` | System V: up to 16 bytes whose eightbyte classes fit in the registers left come from the register save area through a 16-byte temporary; otherwise from the overflow area, aligned to 16 when the type is |
| Include order | `"x"` next to the file, every `-I`, every `-isystem`, then the system and compiler headers, every `-idirafter`; and gcc's predefined `__linux__`, `__unix__`, `__ELF__` and their variants |
| Static initializers | `c ? &a : &b` with a constant `c` is an address constant; a `char` array takes a string literal in parentheses |
| Flexible array members | a static struct may initialize its flexible array member: the data is written and the object, and its symbol's size, grow to its end, as in gcc. Python's dictionaries depend on it |
| `#pragma pack` | the preprocessor passes a marker through, the tokens carry the value, a struct body takes it: members align to at most N, bit-fields go at the next free bit, a zero-width one still aligns to its type |
| Bit-fields and enums | gcc's layout for `char`, `short` and `_Bool` bit-fields and for packed ones (a packed bit-field may span 9 bytes); enums take `unsigned int`, `int`, `unsigned long` or `long` by their values |
| Over-aligned locals | a local aligned to more than 16 makes the plain generator realign the frame: a second frame at an aligned rbp, with the old rbp, the return address and a copy of the stack arguments |
| Calls with gcc's code | a packed struct with a misaligned field is passed in memory; stack arguments aligned to 16 or 32 are placed so on both sides |

`cc` learned to link programs itself at the same time, with musl's crt files and `libc.a` ([compiler.md](compiler.md)).

## Still missing

- `_Complex`, `__int128` division and conversions between `__int128` and floating point.
- SSE instructions and the `"x"` constraint in asm; `.cfi_*` unwind tables from `.s` files; macros and conditionals in `.s` files.
- `__builtin_fpclassify`, `__builtin_isinf_sign`; `sqrt` of a constant in a static initializer.
- An inner VLA dimension in a parameter (`int d[n][m]`).
- Computed goto. Python is built without it.
