# The C that DeviOS's compiler takes

Every line of C in the kernel and the programs is written in this dialect, so that DeviOS can compile itself.

Target: x86-64 System V, LP64 (`int` 32, `long` and pointers 64, `char` signed), freestanding.
Command line: kernel-conventions.md section 4 (`cc [-O0|-O1|-O2|-Os|...] [-D..] [-U..] [-I..] [-isystem D]
[-idirafter D] [-include F] [-nostdinc] -c SRC -o OUT.o`, `cc -E SRC`). `-O0` is this compiler's own code
generator; `-O1`, `-O`, `-Os`, `-Oz`, `-Og` mean level 1 and `-O2`, `-O3` level 2 (the optimizer;
without it every level compiles like `-O0`). gcc-only flags (`-ffreestanding`, `-fno-*`, `-mno-*`,
`-mcmodel=small`, `-W*`, `-g`, `-std=*`, ...) are accepted and ignored. Errors print as `file:line: error: ...`.
(`-ffunction-sections` and `-fdata-sections`, and their `-fno-` forms, take effect
with gcc's section names; `-ffunction-sections` also adds the type-layout note `.note.dvlayout`, which
`-fdvlayout` / `-fno-dvlayout` force on or off. The names and the note's format are in the header
comments of `compiler/x64.c` and of the note's code at the end of `compiler/parse64_decl.c`.)

## Accepted

### Preprocessor (C11, plus GNU and C23 pieces)
- `#include <...>` / `"..."` / `#include MACRO`: `"x"` next to the including file first; then each `-I`
  / `-isystem` dir in order; then the compiler's own headers; then each `-idirafter` dir. `hostcc` adds
  `/usr/include` last (like gcc on the PC) unless `-nostdinc`; the kernel's includes never get that far.
  `#pragma once` and `_Pragma("once")`.
- Object-like and function-like macros, variadic macros (`...`, `__VA_ARGS__`, GNU `, ## __VA_ARGS__`,
  C23 `__VA_OPT__(...)`), `#` stringizing, `##` pasting, full rescanning with the no-recursion rule.
- `#if` / `#elif` with the whole C integer constant expression grammar (`defined`, `?:`, all operators,
  64-bit arithmetic), `#ifdef`, `#ifndef`, `#else`, `#endif`, `#undef`, `#error` (fatal).
  `__has_include(...)`, `__has_include_next(...)`, `__has_attribute(x)`, `__has_builtin(x)` (true for what
  this compiler implements), `__has_feature`, `__has_extension`, `__has_c_attribute` (always 0); they also
  work when a macro produces them (glibc's `__glibc_has_attribute`).
- `#pragma` (other than `once`), `_Pragma("...")`, `#line`, `#warning`, `#ident` are ignored.
- Predefined: `__x86_64__`, `__x86_64`, `__amd64__`, `__amd64`, `__LP64__`, `_LP64`, `__STDC__` (1),
  `__STDC_VERSION__` (201112L), `__STDC_HOSTED__` (0), `__DEVIOS_CC__` (1), `__CHAR_BIT__`,
  `__SIZEOF_SHORT/INT/LONG/LONG_LONG/POINTER/SIZE_T/PTRDIFF_T/INT128__`, `__BYTE_ORDER__` and
  `__ORDER_LITTLE/BIG_ENDIAN__`, `__ATOMIC_RELAXED/CONSUME/ACQUIRE/RELEASE/ACQ_REL/SEQ_CST`,
  `__INT_MAX__`, `__LONG_MAX__`, `__LONG_LONG_MAX__`, `__SCHAR_MAX__`, `__SHRT_MAX__`, `__SIZE_MAX__`,
  `__FILE__`, `__LINE__`, `__DATE__`, `__TIME__`, `__COUNTER__`, `__BASE_FILE__`.
  **`__GNUC__` is not defined** (so glibc's headers define `__attribute__(x)` away: in a PC program that
  includes them, put `__attribute__` uses before the first `#include` of the C library, or avoid them).
- `-D`, `-U`, `-include` on the command line, in order.

### Headers that come with the compiler (`compiler/include/`)
`stddef.h` (`size_t`, `ptrdiff_t`, `NULL`, `offsetof`, `max_align_t`, `wchar_t`), `stdint.h` (exact,
least, fast, max and pointer types, limits, `INTn_C` macros), `stdarg.h`, `stdbool.h`, `limits.h`,
`stdalign.h`, `stdnoreturn.h`.

### Types
- `char`, `signed`/`unsigned` `char`/`short`/`int`/`long`/`long long`, `_Bool`, enums, pointers, arrays,
  structs, unions, function pointers, `typedef`, `const`, `volatile`, `restrict` (ignored), `inline`,
  `_Noreturn`.
- `__int128`, `unsigned __int128`, `__int128_t`, `__uint128_t`: `+ - * & | ^ << >>`, compares, `- ~ !`,
  `++ --`, compound assignment, casts to and from every integer type, arguments and return values (rdx:rax),
  static initializers from any constant expression. **No division or remainder** of 128-bit values.
- Bit-fields: every integer type (and `_Bool`), signed and unsigned, named, unnamed and zero-width, in
  structs and unions, `packed` included; gcc's layout; reads, writes, compound assignment, `++`/`--`,
  initializers (positional and designated). No `&` of a bit-field (as in C).
- `typeof` / `__typeof__` / `__typeof` (of a type or an expression).
- `_Alignas(N or type)`, `_Alignof`, `__alignof__`.
- `float` and `double`, computed with SSE as gcc does. `long double` values need `-mlong-double-64` (then it is a `double`); without it only
  declarations may use it. The kernel is built without floating point.

### Declarations and initializers
- Anonymous struct and union members (C11), at any depth.
- Designated initializers: `.field =`, `[index] =`, nested (`.a.b =`, `[i].f =`), through anonymous
  members, mixed with positional ones (which continue after the last designator), GNU ranges
  `[lo ... hi] =`, later designators overriding earlier ones; `= {}` for scalars and aggregates.
- Compound literals `(type){ ... }`: block scope (a fresh object, initialized each time) and file scope /
  static initializers (a static object `__compound_literal.N`, as gcc names it).
- Struct and union values: assignment, passing to and returning from functions with the System V rules
  (<= 16 bytes in registers, larger in memory / through the hidden pointer); interoperates with gcc objects.
- Variadic function definitions: `va_list`, `va_start`, `va_arg`, `va_end`, `va_copy` (`<stdarg.h>` or
  `__builtin_va_*`); `va_list` has gcc's layout, so it can be passed between cc and gcc code.
- Static locals, `extern` at block scope, tentative definitions, `static inline`, `_Static_assert` /
  `static_assert` (with or without a message) at file scope, in blocks and in struct member lists.
- `__attribute__((...))`: `aligned` / `aligned(N)`, `packed`, `section("...")`, `used`, `weak` take effect;
  `unused`, `maybe_unused`, `noreturn`, `noinline`, `always_inline`, `cold`, `hot`, `format(...)`,
  `nonnull(...)`, `warn_unused_result`, `deprecated`, `const`, `pure`, `malloc` and other unknown names are
  accepted and ignored. `alias` and `visibility` are taken; `vector_size` and `cleanup` are errors.
  `__attribute__((fallthrough));` is a statement.

### Statements and expressions
- Arrays of variable length (`int a[n]`), `alloca`, `__thread`, wide and UTF-8 strings.
- All C statements, `case` ranges (`case 'a' ... 'f':`, GNU), labels and `goto`.
- GNU statement expressions `({ ...; value; })` (inside functions), including void ones and struct values.
- GNU `a ?: b` (`a` evaluated once).
- Integer literals: decimal, octal, hex, binary `0b...` (C23 / GNU), with `u`/`l`/`ll` suffixes; character
  constants with every escape; string literals with escapes and concatenation.
- Usual conversions, `sizeof`, casts, comma, every assignment operator; signed overflow wraps and
  out-of-range conversions to signed types are modulo 2^n (gcc's implementation-defined choices).

### Builtins
`__builtin_va_start/arg/end/copy/list`, `__builtin_frame_address(n)`, `__builtin_return_address(n)`,
`__builtin_bswap16/32/64`, `__builtin_ctz/ctzl/ctzll`, `__builtin_clz/clzl/clzll`,
`__builtin_popcount/popcountl/popcountll`, `__builtin_ffs/ffsl/ffsll`, `__builtin_expect`,
`__builtin_unreachable`, `__builtin_trap` (ud2), `__builtin_offsetof` (through anonymous members),
`__builtin_constant_p` (1 for integer constant expressions, else 0); `__builtin_memcpy`, `memmove`,
`memset`, `memcmp`, `strlen`, `strcmp`, `strncmp`, `strcpy`, `strncpy`, `strchr`, `strrchr`, `strcat`,
`abort` (calls to the plain functions). Constant arguments to bswap/ctz/clz/popcount/ffs fold.

Atomics (lock-prefixed or naturally atomic, sequentially consistent whatever memory order is passed):
`__atomic_load_n`, `__atomic_store_n`, `__atomic_exchange_n`, `__atomic_compare_exchange_n`,
`__atomic_fetch_add/sub/and/or/xor`, `__atomic_add/sub/and/or/xor_fetch`, `__atomic_thread_fence`,
`__atomic_signal_fence`; `__sync_fetch_and_add/sub/and/or/xor`, `__sync_add/sub/and/or/xor_and_fetch`,
`__sync_val_compare_and_swap`, `__sync_bool_compare_and_swap`, `__sync_lock_test_and_set`,
`__sync_lock_release`, `__sync_synchronize`. Operands: 1, 2, 4 or 8-byte integers and pointers.

### Inline asm (AT&T syntax, assembled by the compiler itself)
- `__asm__ [volatile] ( "template" [: outputs [: inputs [: clobbers]]] )` and file-scope `__asm__("...")`
  (start it with `.text` or `.data`, as kernel/panic.c and task.c do).
- File-scope asm: labels (defining C-visible symbols), `.text`, `.data`, `.section name[,...]`,
  `.globl`/`.global`, `.type name,@function|@object`, `.size name, .-name`, `#` comments, `call`/`jmp`
  to C symbols, and every instruction below.
- Constraints: `r q a b c d S D m i n N Nd 0-9 g`, multi-letter alternatives with `r`, `q` or `g`
  (`rm`, `qm`, `ri`, `rn`, `g`: a register, or an immediate for a constant input), modifiers `=`, `+`, `&`.
  Clobbers: any register name, `cc`, `memory`.
- Operand modifiers: `%b0 %w0 %k0 %q0 %h0 %c0`; `%%` for a literal `%`.
- Instructions (b/w/l/q suffixes where they apply; reg, memory and `$imm` operands with any addressing):
  `mov` (also `$imm` to memory, segment registers, `%cr0/2/3/4`), `movzb*`/`movzw*`/`movsb*`/`movsw*`/
  `movslq`/`movzx`/`movsx`, `cmovCC`, `xchg`, `lea`, `push`/`pop`, `pushf`/`popf`(`q`),
  `add or adc sbb and sub xor cmp test`, `inc dec not neg mul imul div idiv`,
  `shl sal shr sar rol ror rcl`, `bsf bsr popcnt lzcnt tzcnt`, `bt bts btr btc`, `bswap`, `cmpxchg`, `xadd`,
  `setCC`, `lock rep repe repz repne repnz` prefixes, `movs stos lods cmps scas`, `cld std clc stc`,
  `in`/`out`, `cpuid rdtsc rdmsr wrmsr rdrand rdseed`, `lfence mfence sfence pause nop hlt cli sti`,
  `lgdt lidt ltr invlpg clflush wbinvd`, `int $n`, `int3`, `ud2`, `ret`, `leave`, `iretq`.

## Not accepted (errors, never silently miscompiled)
- `_Complex`, `_Generic`, computed goto (`&&label`, `goto *p`), nested functions, `__label__`, multi-character constants.
- `__int128` division and remainder.
- Builtins not listed above (e.g. `__builtin_prefetch`, `__builtin_choose_expr`,
  `__builtin_types_compatible_p`, `__builtin_add_overflow`).
- Inline asm: named operands (`%[name]`), `asm goto`, local numeric labels and jumps inside a template
  (`1: ... jnz 1b`), constraints `Q e K A` and other machine constraints, instructions not listed above.

## Known differences from gcc (accepted code that behaves differently)
- A bit-field wider than `int` (e.g. `unsigned long x : 40`) is read as its declared type: `s.x + 1`
  is computed in 64 bits (clang does this too); gcc computes in the bit-field's own 40-bit precision. The
  stored value is the same; only arithmetic directly on such a field read can differ. The tree has no
  bit-fields today.
- `-O0` code is larger and slower than gcc's (a kernel built at `-O0` is about 2.1 MB against gcc's 1 MB);
  the optimizer is the `-O1`/`-O2` path.
- gcc's `-O0` calls `memset` for large zeroed locals and makes `CSWTCH` tables for some switches; this
  compiler uses `rep stosb` and compare chains, so those symbols do not appear in its objects.
