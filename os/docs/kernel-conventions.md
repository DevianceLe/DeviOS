# Conventions for kernel and program code

- **Every line of C must compile with DeviOS's own compiler** (`docs/c-dialect.md`): that is how DeviOS compiles itself.
- **The kernel** is freestanding C without a C library, floating point or SSE. `klib.h` has strings, memory and printing, `klog()` in
  `debug.h` writes to the log.
- **The toolchain's own sources** (`compiler/`, `user/build/`) keep to the plainest C, so that an older DeviOS can build a newer one.
- **A new file** goes into its list in `mk/` or `kernel/mk/lead-modules.mk`. `make` and `build.dv` read the same lists.
- **No AVX**: programs are plain x86-64, so that every 64-bit PC can run them.
- **No secrets in the log**: no typed passwords, no network names, no names of the user's files.

## The toolchain's command lines

The same on the PC, where the binaries are built by gcc as `hostcc`, `hostas`, `hostld` in the tree's build
output, and in the OS (`/usr/bin/cc`, `/usr/bin/as`, `/usr/bin/ld`).

### cc

```
cc [-O0|-O1|-O2] [-D NAME[=VAL]]... [-U NAME]... [-I DIR]... [-include FILE] -c SRC -o OUT.o
cc -E [the same flags] SRC        (preprocessed output on stdout)
```

- **Accepted and ignored:** the gcc flags the Makefile passes (`-m64 -ffreestanding -nostdlib -nostdinc
  -fno-stack-protector -fno-pic -mcmodel=small -mno-red-zone -mgeneral-regs-only -fno-omit-frame-pointer
  -fno-asynchronous-unwind-tables -W* -std=*`).
- **Errors:** `file:line: error: message`. Exit status 0 on success, 1 on an error.
- **Output:** an ELF64 relocatable for x86-64.

### as

```
as -f bin|elf64 [-D NAME[=VAL]]... [-I DIR/] SRC -o OUT
```

- The same meaning as nasm's flags, so `nasm -f bin -DREALHW anim.asm -o anim.bin` becomes
  `as -f bin -DREALHW anim.asm -o anim.bin`.
- `-w±...` is ignored.

### ld

```
ld -T SCRIPT [-m elf_x86_64] [--oformat binary] [-e ENTRY] OBJS... -o OUT          (the kernel)
ld -static [-e _start] OBJS... -o OUT                                                (programs)
```

`-T` accepts the subset of GNU linker scripts that `kernel/linker.ld` and `compiler/linker.ld` use.

### Objects and programs

- **Objects:** ELF64 REL, EM_X86_64.
  - **Relocations:** what gcc `-mcmodel=small -fno-pic` and `elf64.c` emit today: R_X86_64_64, PC32, PLT32, 32,
    32S.
  - **Sections:** `.text*`, `.rodata*`, `.data*`, `.bss*` and the stack sections `pm.asm` uses.
- **Programs:** static ELF64 ET_EXEC, linked at 0x400000, entry `_start`, with the System V AMD64 process start
  (argc, argv, envp and auxv on the stack).
    - Programs make system calls with the `syscall` instruction and Linux's numbers.
