# The assembler and the linker

DeviOS has its own assembler, linker and archiver, written from scratch next to the compiler in `compiler/`. They speak the languages of the
tools DeviOS was first built with: the assembler takes nasm's language, the linker takes GNU ld's options and linker scripts, the archiver
writes GNU ar's archives. For the input DeviOS's tree gives them, they write the same bytes as those tools. This document is for people who
build DeviOS with them, or who write assembly for DeviOS.

There are two assemblers. `as` takes nasm's Intel syntax and assembles the boot code and the kernel's `.asm` files. The compiler has an AT&T
(GNU as) assembler built in, for `.s` and `.S` files and for asm in C files ([c-dialect.md](c-dialect.md)).

## The programs

| | On the PC | In DeviOS | Source |
|---|---|---|---|
| Assembler, nasm's language | `compiler/hostas` (`make hostas`) | `/usr/bin/as` | `as_*.c` |
| AT&T assembler | built into `compiler/hostcc` | built into `/usr/bin/cc` | `gas.c`, `gas_out.c`, `codegen.c` |
| Linker | `compiler/hostld` (`make hostld`) | `/usr/bin/ld` | `ld_*.c` |
| Archiver | `compiler/hostar` (`make hostar`) | `/usr/bin/ar`, also called as `ranlib` | `ar_main.c` |

## Using them

```bash
as -f elf64 -I kernel/ kernel/pm.asm -o pm.o            # nasm's language, an ELF64 object
as -f bin boot.asm -o boot.bin                          # a flat binary (the boot sector)
ld -T kernel/linker.ld -o kernel.elf OBJS...            # a link with a script
ld -static -e _start crt1.o main.o -L/usr/lib -lc -o prog  # a static Linux program, the built-in layout
ar rcs libfoo.a a.o b.o                                 # an archive with its symbol index
cc -c start.s -o start.o                                # AT&T syntax goes through the compiler
```

On the PC, the whole build can use them instead of nasm and GNU ld:

```bash
make ASM=$PWD/compiler/hostas LD=$PWD/compiler/hostld
```

### as

    as -f bin|elf64 [-D NAME[=VAL]]... [-I DIR/]... SRC -o OUT

- `-d` and `-i` are the same as `-D` and `-I`. `-w...`, `-W...` and `-O...` are accepted and ignored.
- The preprocessor has `%define`, `%xdefine`, `%assign`, `%undef`, `%if`/`%ifdef`/`%ifndef`/`%elif`/`%else`/`%endif` (and their variants),
  `%macro` with parameters, `%rep`, `%include`, `%error` and `%warning`.
- Labels, local labels (`.name`), `equ`, `times`, `db`/`dw`/`dd`/`dq`, `resb` and its kin, `align`, `alignb`, `section`, `global`,
  `extern`, `bits`, `default`, `org`, `incbin`, and expressions with `$` and `$$`.
- The instructions are those of the integer instruction set, the system instructions, the x87 control set (`fninit`, `fldcw`, `fnstsw`, ...)
  and the FPU-state instructions (`fxsave64`, `xsave64`, `ldmxcsr`, ...). The encodings are kept as templates in the style of nasm's
  `insns.dat` (`as_tab.c`).
- Jumps start short and grow to near forms while their target is out of reach; the passes repeat until no label moves.

### ld

    ld -T SCRIPT [-m elf_x86_64] [--oformat binary] [-e ENTRY] OBJS... -o OUT
    ld -static [-e _start] [-L DIR]... INPUTS... -o OUT

- **Inputs** are taken in command-line order and resolved as they come, as GNU ld does: objects, archives, `-lNAME` (`libNAME.a` in the
  `-L` directories), `-l:FILE`, `--start-group ... --end-group` (also `-( ... -)`), `--whole-archive`, `-u SYMBOL`, `--defsym NAME=VALUE`,
  `-nostdlib`.
- **With a script** (`-T`), the script decides the layout. The kernel's `kernel/linker.ld` is the main user.
- **Without a script** a built-in one lays out a Linux program at 0x400000: the ELF header, `.init`, `.text`, `.fini` and `.rodata` in one
  read/execute segment; the TLS template, the init and fini arrays, `.data.rel.ro`, `.got`, `.data` and `.bss` in a read/write one on the next
  page. The symbols GNU ld provides (`__init_array_start`, `_end`, `__bss_start`, `etext`, `__ehdr_start`, ...) are defined when something
  refers to them.
- It handles thread-local storage (initial-exec accesses are relaxed to local-exec), a GOT for `@GOTPCREL`, COMDAT groups (C++), init and
  fini arrays sorted by priority, and `-z stack-size=N` for the main thread's stack.
- `.eh_frame` is kept only when the program refers to `__eh_frame_start`, which the C++ unwinder does. Otherwise `.comment`, `.note*`,
  `.eh_frame` and `.eh_frame_hdr` are left out.
- Options that make sense for gcc's driver and not here are accepted and ignored: `--gc-sections`, `--as-needed`, `--eh-frame-hdr`,
  `--build-id`, `-O`, most `-z` options, `--hash-style`, `-Map` and others.

### ar

    ar {r|q|d|t|x|p|s}[cvsSuDUo] ARCHIVE [MEMBER...]
    ranlib ARCHIVE...

`r` replaces or appends, `q` appends, `d` deletes, `t` lists (with `v`: modes and sizes), `x` extracts, `p` prints, `s` writes the symbol
index. The archives are GNU format, deterministic (new members get date 0, uid 0, gid 0, mode 644), byte for byte what `ar rcsD` writes.

## How they work

- **as**: `as_pp.c` is the preprocessor, `as_expr.c` the expressions, `as_parse.c` the statements, `as_enc.c` and `as_tab.c` the encoder,
  `as_main.c` the passes, sections, labels and data, `as_out.c` the flat binary or the ELF64 object.
- **ld**: `ld_main.c` reads the command line, the objects and the archives and keeps the global symbol table; `ld_script.c` parses and
  carries out the linker script (or the built-in one); `ld_merge.c` merges string sections as GNU ld does; `ld_out.c` lays out the segments
  and writes the ELF or the flat binary.
- **ar**: `ar_main.c` alone.
- Both `as` and `ld` touch the outside world only through six `aio_*` calls (`asld.h`): `asld_host.c` implements them on the PC,
  `runtime.c` in DeviOS. `asld_util.c` has what they share.
- They are written in the plain part of the dialect (no function-like macros, designated initializers, compound literals, struct values or
  system headers), so that DeviOS builds them with its own compiler.

Some details had to be copied exactly to get the same bytes as nasm and GNU ld:

- nasm: `$` is fixed for a whole statement; only externs that are used are written; an unsized memory operand takes the size of the other
  operand, or the mode's size for `push`, `pop`, `jmp` and `call`, else the smallest that fits; a word alone on a line is a label (nasm warns
  about it, and so does this `as`, so a mistyped instruction is never silent).
- GNU ld: input sections in command-line order within each script statement; gaps in code filled with long NOPs; string merging with its
  grouping, suffix sharing and padding rules; symbols ordered as GNU ld orders them (locals per file with an `STT_FILE`, hidden symbols made
  local, globals in its hash order); segments split where GNU ld splits them; `PT_GNU_STACK` only when an input has `.note.GNU-stack`;
  the largest COMMON symbol wins; orphan sections go after the last section of their kind.

## Limits

- `as`: no SSE, AVX or x87 arithmetic. `-f bin` with several sections is refused.
- AT&T assembler: no macros, conditionals, `.include`, `.incbin`, `.org`, floating-point data or Intel syntax. `.cfi_*` directives are
  ignored, so assembly files have no unwind tables.
- `ld`: only `-m elf_x86_64`. No shared libraries, no position-independent executables, no `-r`, no IFUNC symbols. With
  `--oformat binary` the result is what `objcopy -O binary` makes of hostld's ELF; the build makes its flat files from ELF with its own tools anyway.
- Without a script, `ld -static` is not byte for byte GNU ld's (whose default script is much larger); such programs are checked by running
  them.
- `ar`: no `m`, no `a`, `b` or `i` positions, no thin archives, no 64-bit symbol index.
- Anything they do not support is an error with a file and a line, never silently skipped.
