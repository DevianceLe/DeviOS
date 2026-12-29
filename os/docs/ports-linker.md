# Linking real programs: archives, TLS and init arrays

DeviOS's linker started out linking the kernel with a script. To link musl's `libc.a` into Python and git ([ports.md](ports.md)) it learned
what a static Linux program needs: archives, thread-local storage, a GOT, init and fini arrays and GNU ld's way of resolving symbols. The
archiver `ar` came with it. This document says how `ld -static` and `ar` behave, for people who link programs in DeviOS or work on the
linker. The overview of both tools is [assembler-linker.md](assembler-linker.md).

## Using it

You rarely call `ld` yourself: `cc` runs it ([compiler.md](compiler.md)). By hand:

```bash
ld -static /usr/lib/crt1.o /usr/lib/crti.o main.o -L/usr/lib -lz -lc /usr/lib/crtn.o -o prog
ld -static -e _start start.o prog.o -o prog          # no C library at all
ar rcs libfoo.a a.o b.o                               # an archive with its index
ar t libfoo.a                                         # what is in it
```

## How `ld -static` resolves symbols

Inputs are loaded in command-line order and their symbols resolved as they come, as GNU ld does:

- **Objects** are taken whole, at once.
- **Archives** (`lib.a`, `-lNAME` for `libNAME.a` in the `-L` directories and then `/usr/local/lib`, `/lib`, `/usr/lib` unless `-nostdlib`,
  `-l:FILE`) are scanned where they stand. A member is pulled only to define a symbol that is undefined and has a non-weak reference; the scan
  repeats within the archive until nothing new comes. A common symbol pulls a member only if the member really defines it. An archive without
  an index gets one made from its members. Members are laid out in the order they were pulled.
- **Groups**, `--start-group ... --end-group` (or `-( ... -)`), are rescanned until a pass pulls nothing. `--whole-archive` takes every
  member. `-u SYMBOL` counts as undefined before all inputs; `--defsym NAME=EXPR` defines one.

The rules for symbols:

- A strong definition beats a weak one. Two strong ones are an error that names both objects.
- A common symbol beats a weak definition and loses to a strong one; commons merge to the largest size and alignment.
- The most constraining visibility wins. An undefined weak symbol is 0.
- An undefined strong symbol is an error naming the first object whose relocation needs it. Like GNU ld, an undefined symbol that no
  relocation uses is not an error.
- Of COMDAT groups with the same signature (C++), the first is kept and the others are thrown away.

## What it builds

- **The layout:** the ELF header, `.init`, `.text`, `.fini` and `.rodata` in one read/execute segment at 0x400000; then a read/write one with
  the TLS template, the init and fini arrays, `.data.rel.ro`, `.got`, `.data` and `.bss`. There is no `PT_INTERP` and no `PT_PHDR`: the
  programs are static. `.note.GNU-stack` gives `PT_GNU_STACK`, and `-z stack-size=N` puts N there, which musl takes as the size of new
  threads' stacks.
- **Thread-local storage:** `.tdata*`, then `.tbss*`, make the template. `PT_TLS` has the size of `.tdata` on file and reaches to the end of
  `.tbss` in memory, aligned to the largest alignment. `TPOFF` relocations are computed from the end of the template, as on x86-64 Linux.
  Initial-exec accesses (`GOTTPOFF`) are rewritten to local-exec exactly as GNU ld rewrites them (`mov` becomes `mov $imm`, `add` becomes
  `lea`); a form it cannot rewrite gets a GOT slot with the offset.
- **The GOT:** `GOTPCREL`, `GOTPCRELX` and `REX_GOTPCRELX` from position-independent objects get 8-byte slots in `.got`. `GOTPC32`,
  `GOTPC64`, `GOTOFF64` and `_GLOBAL_OFFSET_TABLE_` work.
- **Init and fini:** `.preinit_array`, `.init_array` and `.fini_array`, with numbered priorities sorted first as GNU ld's
  `SORT_BY_INIT_PRIORITY` does; `.init` and `.fini` joined in input order (musl's `crti.o` and `crtn.o`). The array start and end symbols are
  defined when something refers to them, also for empty arrays.
- **Symbols GNU ld provides**, when something refers to them: `__executable_start`, `__ehdr_start`, `etext`, `_etext`, `__etext`, `edata`,
  `_edata`, `__bss_start`, `end`, `_end`, and `__start_SEC` and `__stop_SEC` for sections named like C identifiers.
- **Left out:** `.comment`, `.note*`, and `.eh_frame` with `.eh_frame_hdr`, unless the program refers to `__eh_frame_start` (C++ exceptions,
  [cxx.md](cxx.md)). Unknown sections go after the last section of their kind.

The script language also grew for this: `PROVIDE_HIDDEN`, `HIDDEN`, `SORT_BY_INIT_PRIORITY`, `SORT_NONE` and nested `SORT(...)`. A `PROVIDE`
nobody refers to creates no symbol and keeps no empty section. Links that worked before, the kernel's among them, give the same bytes as
before.

## ar

    ar {r|q|d|t|x|p|s}[cvsSuDUo] ARCHIVE [MEMBER...]
    ranlib ARCHIVE...

- It writes GNU's format exactly as GNU ar's deterministic mode does: the `/` symbol index whenever a member is an object (also for `ar rc`,
  as GNU ar does; `S` leaves it out), the `//` table for names over 15 characters, and date 0, uid 0, gid 0, mode 644 for new members.
  Members kept from an old archive keep their header fields.
- The index lists, for every object member (ELF64 or ELF32), each defined global, weak or common symbol in symbol-table order.
- `r` replaces members of the same name and appends the rest, `q` appends, `d` deletes the first member of each name, `t` lists (`tv` with
  modes, sizes and dates in UTC), `x` extracts, `p` prints.
- Called by the name `ranlib`, it writes the index of each archive. DeviOS has no separate `ranlib`; for musl's build `ar s` does the job,
  and since `ar rc` writes the index anyway, so does `true`.

Both tools use only the `aio_*` calls of `compiler/asld.h`: `compiler/asld_host.c` on the PC, `compiler/runtime.c` in DeviOS.

## Limits

- No general-dynamic or local-dynamic TLS (`TLSGD`, `TLSLD`, from `-fPIC` code). `gcc -fno-pic`, `-fPIE` and DeviOS's compiler use
  local-exec and initial-exec, which work.
- No IFUNC symbols (an error), no shared libraries, no `-pie`, no `-r`. `--gc-sections` is accepted and ignored.
- `.ctors` and `.dtors` are not folded into `.init_array`.
- `ar`: no `m`, no `a`, `b` or `i` positions, no thin archives, no 64-bit index (archives over 4 GiB).
