# The C that DeviOS's compiler takes

Every line of C in DeviOS, the kernel, the programs and the compiler itself, is compiled by DeviOS's own compiler. So are the ports that
DeviOS builds from their upstream source: musl, zlib, Python, git and bash. This file is the exact list of what that compiler takes: what works,
what is an error, and where it behaves differently from gcc. Read it before you write C for DeviOS, or when a program does not compile.

**The rule:** whatever the compiler does not support is an error, `file:line: error: ...` and exit code 1. It never drops something silently.
The few things it accepts and ignores on purpose are listed below, and so are the few places where it computes something differently from gcc.

C++ has [a document of its own](cxx.md). How the compiler is built inside is in [compiler.md](compiler.md).

## Target

- x86-64, the System V ABI, LP64: `int` has 32 bits, `long` and pointers 64. `char` is signed.
- The output is an ELF64 relocatable object. Objects of this compiler and of gcc link together and call each other (structs, varargs,
  floating point, `__int128` and over-aligned arguments follow the ABI as gcc has it).

## The command line

The same compiler runs under two names. In DeviOS it is `/usr/bin/cc` (and `/usr/bin/c++`), built from `compiler/main.c`. On the PC it is
`compiler/hostcc` (`make compiler/hostcc`), built from `compiler/hostcc.c`. From the same source both write the same bytes.

    cc [OPTIONS] -c SRC [-o OUT.o]           compile one file
    cc [OPTIONS] -E SRC [-o OUT]             the preprocessed text
    cc [OPTIONS] FILE... [-l LIB] [-o OUT]   compile and link (DeviOS's cc only; see compiler.md)

| Option | What it does |
|---|---|
| `-O0` | the plain code generator |
| `-O`, `-O1`, `-Os`, `-Oz`, `-Og` | level 1 of the optimizer ([optimizer.md](optimizer.md)); `-Os` is exactly `-O1` |
| `-O2`, `-O3` | level 2 |
| `-D NAME[=VAL]`, `-U NAME`, `-include FILE` | in command-line order; the `-include` files come before the source |
| `-I DIR`, `-isystem DIR`, `-idirafter DIR`, `-nostdinc` | the include search, see below |
| `-x c`, `-x c++`, `-x assembler`, `-x assembler-with-cpp`, `-x none` | the language, otherwise it comes from the file's ending |
| `-mlong-double-64`, `-mlong-double-80` | `long double` is `double`, or not (see Floating point; the first is the default for a program against the C library) |
| `-mgeneral-regs-only`, `-mno-sse`, `-mno-sse2` | no floating point at all: a floating value is an error, and no SSE register is ever touched (the kernel's flags) |
| `-ffunction-sections`, `-fdata-sections` and their `-fno-` forms | each function in `.text.NAME`, each object in `.data.NAME`, `.bss.NAME` or `.rodata.NAME`, as gcc names them |
| `-fdvlayout`, `-fno-dvlayout` | the `.note.dvlayout` section on or off (default: on with `-ffunction-sections`); it describes the types, for live patches |
| `-fexceptions` | `.eh_frame` for C code too, so that C++ exceptions can pass through it |
| `-std=c++NN`, `-fno-exceptions`, `-fno-rtti` | C++ only ([cxx.md](cxx.md)) |
| `-v`, `--version` | the compiler's name (DeviOS's cc) |

Accepted and ignored, because build files pass them to gcc: every other `-f...`, `-m...`, `-W...`, `-g...`, `-std=` for C, `-w`, `-pipe`,
`-pedantic`, `-ansi`, `-static`, `-pthread`, `-no-pie`, `-ffreestanding` (in DeviOS's cc it also leaves `/usr/include` out of the search),
`-nostdlib` when compiling (for a link it means what it means in gcc), `-MD`, `-MMD`, `-MP` and `-MF`/`-MT`/`-MQ` with their argument (no `.d` files are written). Any other option is an error.

A file ending in `.s` is assembly, `.S` assembly that is preprocessed first (with `__ASSEMBLER__` defined). Both go to the AT&T assembler
([assembler-linker.md](assembler-linker.md)). `.cpp .cc .cxx .C .c++ .cp .CPP` are C++.

Errors look like gcc's: `file:line: error: message`. The first error in the program stops the parser; the preprocessor may report a few
before it.

`__DATE__` and `__TIME__` come from the clock, or from `SOURCE_DATE_EPOCH` when it is set (hostcc), so that two builds can give the same bytes.

## The preprocessor

C11's preprocessor, with these pieces of GNU C and C23:

- `#include <...>`, `#include "..."`, `#include MACRO`, `#include_next`, `#pragma once`, `_Pragma("once")`.
- Object-like and function-like macros, variadic macros with `__VA_ARGS__`, GNU's `, ## __VA_ARGS__` (the comma stays when the argument is
  there but empty, as in gcc) and C23's `__VA_OPT__(...)`, `#` and `##`, rescanning with the no-recursion rule.
- `#if` and `#elif` with the whole integer constant expression grammar in 64 bits. An operand that is not evaluated (`0 && 1/0`) gives no error.
  Floating constants in `#if` are an error.
- `defined`, `__has_include(...)`, `__has_include_next(...)`, `__has_attribute(x)`, `__has_builtin(x)` (true for what this compiler
  implements), and `__has_feature`, `__has_extension`, `__has_c_attribute` (always 0). They also work when a macro produces them.
- `#line N ["file"]` sets `__LINE__`, `__FILE__` and the line numbers of messages.
- `#pragma pack(N)`, `#pragma pack()`, `#pragma pack(push[, N])`, `#pragma pack(pop)` work as in gcc. Every other `#pragma` is ignored, also
  `#pragma GCC visibility`.
- `#warning`, `#ident` and `#sccs` are ignored. `#error` is an error. An unknown directive is an error.
- `-D`, `-U` and `-include` are applied in the order of the command line.

### Where includes are found

`"x"` is looked for next to the file that includes it first. Then the list, in this order:

| | DeviOS's `cc` | `hostcc` on the PC |
|---|---|---|
| 1 | every `-I` directory | every `-I` directory |
| 2 | every `-isystem` directory | every `-isystem` directory |
| 3 | C++ only: `/usr/lib/cc/include/c++` | |
| 4 | `/usr/include` (musl), not with `-nostdinc` or `-ffreestanding` | |
| 5 | the compiler's own headers, `/usr/lib/cc/include` | C++ only: `compiler/include/c++`; then `compiler/include` |
| 6 | every `-idirafter` directory | every `-idirafter` directory, then `/usr/include` (not with `-nostdinc`) |

hostcc finds `compiler/include` next to its own program file, or in `$DEVIOS_CC_INCLUDE/include`. On the PC the C library's headers come
last, as with gcc; the kernel never gets that far.

### Predefined macros

| | |
|---|---|
| The target | `__x86_64__`, `__x86_64`, `__amd64__`, `__amd64`, `__LP64__`, `_LP64`, `__linux__`, `__linux`, `__gnu_linux__`, `__unix__`, `__unix`, `__ELF__` (all 1) |
| The language | `__STDC__` 1, `__STDC_VERSION__` 201112L, `__STDC_HOSTED__` 0, `__DEVIOS_CC__` 1 |
| Sizes | `__CHAR_BIT__`, `__SIZEOF_SHORT__`, `_INT__`, `_LONG__`, `_LONG_LONG__`, `_POINTER__`, `_SIZE_T__`, `_PTRDIFF_T__`, `_INT128__`, `_FLOAT__`, `_DOUBLE__`; `__SIZEOF_LONG_DOUBLE__` with `-mlong-double-64` |
| Limits | `__INT_MAX__`, `__LONG_MAX__`, `__LONG_LONG_MAX__`, `__SCHAR_MAX__`, `__SHRT_MAX__`, `__SIZE_MAX__` |
| Byte order | `__BYTE_ORDER__`, `__ORDER_LITTLE_ENDIAN__`, `__ORDER_BIG_ENDIAN__` |
| Atomics | `__ATOMIC_RELAXED`, `_CONSUME`, `_ACQUIRE`, `_RELEASE`, `_ACQ_REL`, `_SEQ_CST` |
| Floating point | gcc's `__FLT_*__` and `__DBL_*__` values (`MANT_DIG`, `DIG`, `MIN_EXP`, `MAX`, `EPSILON`, `DENORM_MIN`, ...), `__FLT_EVAL_METHOD__` 0, `__FLT_RADIX__` 2, `__GCC_IEC_559` 2; the `__LDBL_*__` ones and `__DECIMAL_DIG__` 17 with `-mlong-double-64` |
| Built in | `__FILE__`, `__LINE__`, `__DATE__`, `__TIME__`, `__COUNTER__`, `__BASE_FILE__`; `__func__` and `__FUNCTION__` inside a function |

**`__GNUC__` is not defined.** musl's headers don't mind. glibc's headers then define `__attribute__(x)` away: in a program for the PC
that includes them, put every use of `__attribute__` before the first `#include` of the C library.

## Headers that come with the compiler

`compiler/include/`, installed as `/usr/lib/cc/include/`:

| Header | What it has |
|---|---|
| `stddef.h` | `size_t`, `ptrdiff_t`, `NULL`, `offsetof`, `max_align_t`, `wchar_t` |
| `stdint.h` | the exact, least, fast, max and pointer types, their limits, the `INTn_C` macros (no `SIG_ATOMIC_*`, `WCHAR_*` or `WINT_*` limits) |
| `stdarg.h`, `stdbool.h`, `limits.h`, `stdalign.h`, `stdnoreturn.h` | as in C11 |
| `unwind.h` | the stack unwinder's interface, for C++ exceptions |
| `c++/` | the C++ library's headers ([cxx.md](cxx.md)) |

Everything else (`stdio.h`, `string.h`, `math.h`, ...) is musl's, in `/usr/include` once the package `musl-dev` is installed
([ports.md](ports.md)). The kernel and the toolchain use none of it.

## Types

- `char`, `signed` and `unsigned` `char`, `short`, `int`, `long`, `long long`, `_Bool`, enums, pointers, arrays, structs, unions, function
  pointers, `typedef`, `const`, `volatile`. `restrict`, `__restrict`, `__restrict__`, `_Noreturn`, `__extension__`, `register` and `auto`
  are taken and have no effect.
- **`__int128` and `unsigned __int128`** (also `__int128_t`, `__uint128_t`): `+ - * & | ^ << >>`, comparisons, unary `- ~ !`, `++ --`,
  compound assignment, casts to and from every integer type, arguments and return values (rdx:rax), static initializers from any constant
  expression. **No division or remainder** of 128-bit values, no conversion between `__int128` and floating point, no `__int128` bit-fields.
- **Enums** take gcc's type: `int`, `unsigned int`, `long` or `unsigned long`, by their values. A constant outside `int`'s range has the
  enum's type, and an enum with values beyond 32 bits has 8 bytes.
- **Bit-fields** of every integer type and `_Bool`, signed and unsigned, named, unnamed and zero-width, in structs and unions, packed ones too,
  with gcc's layout. Reads, writes, compound assignment, `++ --` and initializers work. Storing into a `_Bool` bit-field converts the value
  (`s.f = 2` stores 1).
- `typeof`, `__typeof__`, `__typeof` of a type or an expression.
- `_Alignas(N)`, `_Alignas(type)`, `_Alignof`, `__alignof__`. Locals aligned to more than 16 bytes work: the function then realigns its frame.
- **Variable length arrays** at block scope: any number, nested, in loops, two-dimensional, typedefs of VLA types, `sizeof` at run time,
  pointers to VLAs (`char (*p)[w]`) with `p[i]`, `p + i`, `p - q`, `p += i`. A VLA in a loop does not grow the stack: it is given back at the
  end of its block, and at `break` or `continue` out of it. In a parameter list `a[n]`, `a[*]`, `[static 10]`, `[const]` and `[restrict]` become
  pointers as usual; an inner VLA dimension in a parameter (`int d[n][m]`) is an error.
- `_Thread_local` and `__thread` objects, at file scope, as `static` locals and `extern`. Every access is local-exec (`%fs:0` plus the offset),
  which is right for static programs. `&tls_object` in a static initializer is an error.
- `_Generic(e, TYPE: x, ..., default: y)`. `long` and `long long` are one type here, so the first of the two in a list matches both.
- `_Atomic` as a qualifier, and `_Atomic(T)` as `T`, with `<stdatomic.h>` (in `compiler/include/`) built on the `__atomic_*` builtins below:
  its functions are atomic; a plain `x++` on an `_Atomic` object is not.
- `float`, `double` and `long double`: see the next section. `_Complex` (so also `<complex.h>` and `<tgmath.h>`) and `__auto_type` are errors.

## Floating point

- `float` (4 bytes) and `double` (8 bytes), computed with SSE2 as gcc does, under the System V ABI: arguments in xmm0-7 and then on the
  stack, results in xmm0, structs by their eightbyte classes, varargs with `%al` set and `va_arg(ap, double)` from the register save area.
  Objects of this compiler and of gcc pass floating values to each other in every combination.
- Constants: decimal and hexadecimal (`0x1.8p3`), suffixes `f F l L`, correctly rounded, subnormals, overflow to infinity. Constants fold
  as gcc folds them: `+ - * /`, unary `-`, comparisons, `!`, `?:` and every conversion, also in static initializers
  (`static const double x = 1/DBL_EPSILON;`) and in integer constant expressions (`(int)1.5`).
- **`long double`** is 80-bit x87 in gcc, which this compiler does not have. With `-mlong-double-64` it is the same as `double` (8 bytes,
  as `gcc -mlong-double-64`), and the `__LDBL_*__` macros say so. Without that option `long double` may only appear in declarations
  (prototypes, struct members, pointers): a value, a constant or a call of a function that returns one is an error. C++ always uses
  `-mlong-double-64`. musl, and every program DeviOS builds against it, are compiled with it.
- **A program of your own against the C library** (a compile with neither `-nostdinc` nor `-ffreestanding`) gets `-mlong-double-64` by
  default, as DeviOS's musl was built, and `__STDC_HOSTED__` is 1. `-mlong-double-80` turns the default off. DeviOS's own programs and the
  ports always pass one of the two options, so their objects do not change.
- With `-mgeneral-regs-only`, `-mno-sse` or `-mno-sse2` any floating value is an error. The kernel and the toolchain are built that way.

## Declarations and initializers

- Anonymous struct and union members (C11), at any depth.
- Designated initializers: `.field =`, `[index] =`, nested (`.a.b =`, `[i].f =`), through anonymous members, mixed with positional ones
  (which go on after the last designator), GNU ranges `[lo ... hi] =`, later designators overriding earlier ones, and `= {}`.
- Compound literals `(type){ ... }`: at block scope a fresh object each time; at file scope and in static initializers a static object
  named `__compound_literal.N`, as gcc names it.
- Struct and union values: assignment, arguments and return values by the System V rules (up to 16 bytes in registers, larger ones in memory
  or through the hidden pointer). A struct with a field that is not at a multiple of its size (a packed struct) goes in memory, as in gcc.
- Variadic function definitions: `va_list`, `va_start`, `va_arg`, `va_end`, `va_copy` (`<stdarg.h>` or `__builtin_va_*`). `va_list` has
  gcc's layout. `va_arg` of structs, unions and `__int128` follows the ABI.
- Static locals, `extern` at block scope, tentative definitions, `static inline`, C99 `inline`, `_Static_assert` and `static_assert` (with or
  without a message) at file scope, in blocks and in struct member lists.
- A static struct may initialize its flexible array member (GNU): the data is written and the object grows, as in gcc. An automatic one is
  an error.
- A string literal in parentheses initializes a `char` array: `char d[12] = ("x");`.
- `offsetof` spelled the old way, `(size_t)&((T *)0)->m`, is an integer constant expression, with member chains and constant indexes.
- Asm labels: `int f(int) __asm__("name");`, also on objects and on block-scope `extern` and `static` declarations: the symbol in the object
  is `name`. The label comes before any `__attribute__`.
- Register variables for asm: `register long r10 __asm__("r10");` inside a function. An asm operand `"r"` that names it uses that register.

## Attributes

`__attribute__((...))`, every name also as `__name__`:

| | |
|---|---|
| **Take effect** | `aligned`, `aligned(N)` (also on a typedef, where it may lower the alignment, as in gcc), `packed`, `section("...")`, `used`, `weak`, `alias("target")` (the target must be defined in the same file), `visibility("default" | "hidden" | "protected" | "internal")` (also on `extern` declarations) |
| **Errors** | `ifunc`, `vector_size`, `mode`, `cleanup`, `naked` |
| **Accepted and ignored** | every other name: `unused`, `maybe_unused`, `noreturn`, `noinline`, `always_inline`, `cold`, `hot`, `format(...)`, `nonnull(...)`, `warn_unused_result`, `deprecated`, `const`, `pure`, `malloc`, `returns_nonnull`, `sentinel`, `may_alias`, `nothrow`, `leaf`, ... |

Watch out: **`constructor` and `destructor` are ignored too** in C. A function marked with them is never called by itself. Put a pointer to it
into the section `.init_array` instead (`__attribute__((section(".init_array"), used))`).

`__attribute__((fallthrough));` is a statement.

## Statements and expressions

- Every C statement, labels and `goto`, GNU `case` ranges (`case 'a' ... 'f':`).
- GNU statement expressions `({ ...; value; })` inside functions, also void ones and ones with a struct value.
- GNU `a ?: b` (`a` evaluated once).
- Integer literals: decimal, octal, hexadecimal, binary `0b...`, with `u`, `l` and `ll` suffixes.
- Character constants with every escape; `L'x'` is an `int` (wchar_t), `u'x'` an `unsigned short` (char16_t), `U'x'` an `unsigned int`
  (char32_t), also in `#if`.
- String literals with escapes and concatenation; `L"..."` (an array of `int`), `u"..."` (UTF-16, with surrogate pairs), `U"..."`,
  `u8"..."`. The source is read as UTF-8; `\u` and `\U` are encoded, `\x` and octal escapes are one unit each. A prefix on one of several
  adjacent literals applies to all; two different prefixes are an error.
- The usual conversions, `sizeof`, casts, comma and every assignment operator. Signed overflow wraps, and a conversion to a narrower signed
  type is modulo 2^n: gcc's implementation-defined choices.
- A function must be declared before it is called: there are no implicit declarations. Old-style (K&R) definitions are errors; `int f();`
  declares a function without a prototype.

## Builtins

| | |
|---|---|
| Varargs | `__builtin_va_start`, `_arg`, `_end`, `_copy`, `__builtin_va_list` |
| Frames | `__builtin_frame_address(n)`, `__builtin_return_address(n)` |
| Bits | `__builtin_bswap16/32/64`, `__builtin_ctz/ctzl/ctzll`, `__builtin_clz/clzl/clzll`, `__builtin_popcount/popcountl/popcountll`, `__builtin_ffs/ffsl/ffsll`; they fold when the argument is constant |
| Control | `__builtin_expect`, `__builtin_unreachable`, `__builtin_trap` (`ud2`), `__builtin_constant_p` (1 for an integer constant expression, else 0) |
| Memory | `__builtin_alloca(n)` (16-byte aligned, given back when the function returns), `__builtin_offsetof` (through anonymous members) |
| Library | `__builtin_memcpy`, `memmove`, `memset`, `memcmp`, `strlen`, `strcmp`, `strncmp`, `strcpy`, `strncpy`, `strchr`, `strrchr`, `strcat`, `abort`: calls to the plain functions, which must be declared |
| Floating point | `__builtin_inf`, `__builtin_huge_val`, `__builtin_nan("")`, `__builtin_nan("N")`, `__builtin_nans`, each with `f` and `l`; `__builtin_fabs`, `__builtin_copysign`, `__builtin_sqrt` (also `f`, and `fabsl`, `copysignl`), `__builtin_isnan`, `isinf`, `isfinite`, `signbit`, `isgreater`, `isgreaterequal`, `isless`, `islessequal`, `islessgreater`, `isunordered` |

Any other `__builtin_...` is an error, for example `__builtin_prefetch`, `__builtin_choose_expr`, `__builtin_types_compatible_p`,
`__builtin_add_overflow` (C++ has it), `__builtin_fpclassify`.

### Atomics

Operands of 1, 2, 4 or 8 bytes, integers and pointers. Every atomic is sequentially consistent, whatever memory order is passed.

- `__atomic_load_n`, `__atomic_store_n`, `__atomic_exchange_n`, `__atomic_compare_exchange_n`,
  `__atomic_fetch_add/sub/and/or/xor`, `__atomic_add/sub/and/or/xor_fetch`, `__atomic_thread_fence`, `__atomic_signal_fence`.
- The generic forms `__atomic_load(p, &v, ...)`, `__atomic_store`, `__atomic_exchange`, `__atomic_compare_exchange(p, &exp, &des, ...)`.
  The first three also work on `float` and `double`; the compare-exchange and the arithmetic ones do not.
- `__sync_fetch_and_add/sub/and/or/xor`, `__sync_add/sub/and/or/xor_and_fetch`, `__sync_val_compare_and_swap`,
  `__sync_bool_compare_and_swap`, `__sync_lock_test_and_set`, `__sync_lock_release`, `__sync_synchronize`.

`<stdatomic.h>` is built on these builtins (see `_Atomic` above).

## Inline asm

AT&T syntax, encoded by the compiler itself (`compiler/codegen.c`).

- `__asm__ [volatile] ("template" [: outputs [: inputs [: clobbers]]]);` (also `asm` and `__asm`), and file-scope `__asm__("...")`.
- **Constraints:** `r q a b c d S D m i n N Nd 0`-`9 g`, and alternatives with `r`, `q` or `g` in them (`rm`, `qm`, `ri`, `rn`, `g`: a register,
  or an immediate for a constant input). Modifiers `=`, `+`, `&`. An `"m"` operand must be in memory (a variable, a dereference, a member).
- **Operand modifiers:** `%b0 %w0 %k0 %q0 %h0 %c0`; `%%` is a `%`. At most 10 operands (`%0` to `%9`).
- **Clobbers:** any register name, `cc`, `memory`. An asm that clobbers or names rbx or r12-r15 gets them saved around it. rsp and rbp cannot
  be clobbered.
- **Instructions** (with b/w/l/q suffixes where they apply; register, memory and `$imm` operands with any addressing, segment prefixes such as
  `%fs:0`, and `sym(%rip)`):
  - moves: `mov` (also to and from segment, control and debug registers), `movabs`, `movzb* movzw* movsb* movsw* movslq movzx movsx`,
    `cmovCC`, `xchg`, `lea`, `push`, `pop`, `pushf`, `popf`, `bswap`, `cmpxchg`, `xadd`;
  - arithmetic: `add or adc sbb and sub xor cmp test`, `inc dec not neg mul imul div idiv` (and the two- and three-operand `imul`),
    `shl sal shr sar rol ror rcl`, `bsf bsr popcnt lzcnt tzcnt`, `bt bts btr btc`, `setCC`, `cltq cqto cltd cwtl cbtw`;
  - strings: `movs stos lods cmps scas` with the `lock rep repe repz repne repnz` prefixes;
  - flags and fences: `cld std clc stc lfence mfence sfence pause nop` (also `nopw`/`nopl` with an operand);
  - system: `in out cpuid rdtsc rdmsr wrmsr rdrand rdseed hlt cli sti lgdt lidt sgdt sidt ltr str lldt sldt invlpg clflush wbinvd`,
    `int $n`, `int3`, `ud2`, `ret`, `ret $n`, `leave`, `iretq`, `call *op`, `jmp *op`;
  - FPU state: `fninit fnclex fwait emms fldcw fnstcw fnstsw fldenv fnstenv frstor fnsave stmxcsr ldmxcsr fxsave fxrstor xsave xrstor xsaveopt
    xsavec xsaves xrstors` (and the `64` forms), `xgetbv xsetbv`;
  - virtualization, for the virtual machine add-on: Intel's `vmxon vmptrld vmclear vmptrst vmread vmwrite vmlaunch vmresume vmxoff vmcall
    vmfunc invept invvpid invpcid` and AMD's `vmrun vmload vmsave vmmcall clgi stgi skinit invlpga`;
  - `.byte` in an asm statement.

  `compiler/codegen.c` lists every form at its top. An instruction that is not there is an error.
- **Not supported** (errors): named operands (`%[name]`), `asm goto`, labels and jumps inside an inline template (`1: ... jnz 1b`), the
  constraints `x Q e K A` and the other machine constraints, SSE and x87 arithmetic.

File-scope asm and `.s` files go through the AT&T assembler, which does have labels (also `1:` with `1b` and `1f`), jumps, sections and
data directives: [assembler-linker.md](assembler-linker.md). C symbols named there are the C file's symbols.

## Not accepted (errors)

- `_Complex`, `__auto_type`, `__int128` division and remainder, conversions between `__int128` and floating point.
- Computed goto (`&&label`, `goto *p`), nested functions, `__label__`, multi-character constants (`'ab'`).
- `long double` values without `-mlong-double-64` (the default only for programs against the C library); any floating value with `-mno-sse`
  or `-mgeneral-regs-only`.
- The attributes `ifunc`, `vector_size`, `mode`, `cleanup`, `naked`.
- Builtins not listed above.
- In inline asm: named operands, `asm goto`, labels in a template, unlisted constraints and instructions.
- An inner VLA dimension in a parameter; `++` and `--` on a pointer to a VLA; automatic initialization of a flexible array member.
- K&R function definitions, implicit function declarations.

## Known differences from gcc

Code that compiles and behaves differently:

- A bit-field wider than `int` (`unsigned long x : 40`) is read as its declared type: `s.x + 1` is computed in 64 bits, as clang does. gcc
  computes in the bit-field's own 40 bits. The value stored is the same; only arithmetic directly on such a read can differ.
- `__attribute__((constructor))` and `destructor` are ignored (see Attributes).
- `max_align_t` has 16 bytes; gcc's has 32.
- `#pragma GCC visibility push/pop` is ignored; the `visibility` attribute works.
- Atomics are always sequentially consistent: stronger than asked, never weaker.
- `-O0` code is larger and slower than gcc's `-O0`. gcc calls `memset` for large zeroed locals and makes `CSWTCH` tables for some switches;
  this compiler uses `rep stosb` and compare chains, so those symbols do not appear in its objects.

## Limits

| | |
|---|---|
| Arguments in one call | 64 (C++: 60) |
| Asm operands | 10; a template of at most 1024 characters |
| Nested `#if` | 128 |
| Files in one compile | 4096 |
| `-I` directories | 64 |
| Files with `#pragma once` | 256; more are read again |
| `#pragma pack(push)` depth | 64 |

## The toolchain's own sources

The compiler, the assemblers, the linker, the archiver and the build tool are written in this dialect too, so that DeviOS compiles them
itself. Many of their files keep to a plainer part of it on purpose (no function-like macros, designated initializers, compound literals,
variadic definitions or system headers; their header comments say so), so that an older DeviOS compiler can still build a newer one.
The rules for kernel code are in [kernel-conventions.md](kernel-conventions.md).
