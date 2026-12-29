# Conventions for kernel and program code

The rules that every change to DeviOS's C code keeps, and the command lines of its toolchain. Read this before your first change; the kernel's own
design is in [small-core](small-core.md), and how the kernel uses several processors in [smp-kernel](smp-kernel.md).

## The rules

- **Every line of C must compile with DeviOS's own compiler** ([c-dialect](c-dialect.md)): that is how DeviOS builds itself. A PC builds with
  gcc, and DeviOS's build of the same source must give a working system too ([selfbuild](selfbuild.md)).
- **The kernel is freestanding C** without a C library, floating point or SSE. `kernel/klib.h` has strings, memory, formatting, the heap and the
  DMA pool; `klog()` in `kernel/debug.h` writes to the log.
- **The toolchain's own sources** (`compiler/`, `user/build/`) keep to the plainest C, so that an older DeviOS can build a newer one.
- **A new file goes into its list:** the core's objects in `mk/kernel.mk` (`R3_KOBJS`), an add-on in `kernel/mk/lead-modules.mk`, a program in its
  `mk/*.mk`. `make` and DeviOS's own build file `build.dv` read the same lists.
- **No AVX:** programs are plain x86-64, so that every 64-bit PC can run them.
- **No secrets in the log:** no typed passwords, no network names, no names of your files.
- **A new package name** goes into `pkg/names.txt`; the build stops on a name that is missing there, or a file that is in two packages
  ([packages](packages.md)).

## Kernel code

**Flags.** The core and the add-ons are built with

```
-m64 -ffreestanding -nostdlib -fno-stack-protector -fno-pic -mcmodel=small -mno-red-zone -mgeneral-regs-only
-fno-omit-frame-pointer -fno-asynchronous-unwind-tables -ffunction-sections -fdata-sections
```

and an add-on with `-DMODULE` besides. Every function and every variable has a section of its own: the live patcher compares them one by one,
and a swapped add-on keeps its variables by their sections ([core-swap](core-swap.md)). Keep frame pointers: the patcher reads stacks by them.

**How work runs** (`kernel/task.h` has the whole model):

- Kernel tasks are cooperative: a task runs until it blocks or calls `task_yield()`. Long loops yield every 20 ms or so and never go 5 seconds
  without; the watchdog panics after 10 seconds without a pass of the main loop.
- Nothing blocks on task 0 (the main loop, pollers, UI handlers): blocking calls return `-EAGAIN` there. Long work goes into a task
  (`task_spawn`).
- Kernel code holds the big kernel lock and needs no other lock against itself. Code that runs without it (some system calls, interrupt
  handlers, jobs on other processors) takes its own `kspinlock` and keeps the lock order ([smp-kernel](smp-kernel.md)).
- Interrupt handlers only set flags and acknowledge; drivers poll from the main loop or a task.

**Add-ons** (`kernel/module.h` is the contract, [addons](addons.md) the guide):

- One main C file per add-on in `kernel/addons/<group>/`, which includes its other files.
- Call only what an export table has (`kernel/kexports.c`, `kexports_add.c`, `kexports_ux.c`); new exports go into `kexports_add.c`.
- The core calls an add-on only through `mod_call`, so a crash in it ends the call, not the system. Cast `mod_call`'s result to the function's own
  type.
- A swapped add-on keeps every variable at file level with a name of its own, and raises `state_version` when a struct it keeps changes its form.
- A device file is registered with `vfs_synth_node_mod(..., self)`, so it belongs to its add-on.

**Code that can be patched live** ([small-core](small-core.md), [core-swap](core-swap.md)):

- A struct, an enum value or a variable that holds running data keeps its form; new data goes into a new variable.
- An endless loop is a tiny frame around a `noinline` body.
- A function that is always on some stack, or part of the patcher's stop, is marked `DV_NOPATCH(fn)` and kept tiny.
- Do not renumber a `#define` whose number data in memory holds: add a new one.

**The log** (`kernel/debug.h`):

- `klog(level, fmt, ...)` with `KLOG_ERR` to `KLOG_DEBUG`. Each line gets `[SSSSS.mmm] ` in front: seconds and milliseconds since the start.
  `KLOG_DEBUG` lines go to the log ring and `dmesg`, and to COM1 only with `loglevel=7`.
- Start a line with the part's name and a colon (`net: `, `module: `, `bootslot: `). Lines that other parts look for, such as `wm: desktop up` and
  `coreswap: up`, keep their exact words.
- Reserved: only a real panic logs `kernel: PANIC` or `panic:`; a contained fault of a program logs `*** CPU FAULT vec=N` and then a line with
  `*** ring 3: the program is ended`; nobody else logs `*** CPU FAULT`.

**Debug builds:** `make DEBUG=1` builds every kernel object with `-g -DDEBUG`: `assert()` is active, the heap is poisoned and has red zones,
and the crash triggers are there (the `debug` command, Ctrl+Alt+Shift+F12, `debug.trigger=`). The choice is remembered, and flipping it rebuilds the
whole kernel.

## The toolchain's command lines

The same on a PC, where gcc builds the tools as `compiler/hostcc`, `compiler/hostas` and `compiler/hostld`, and in DeviOS (`/usr/bin/cc`,
`/usr/bin/as`, `/usr/bin/ld`). More: [compiler](compiler.md), [assembler-linker](assembler-linker.md).

### cc

```
cc [-O0|-O1|-O2] [-D NAME[=VAL]]... [-U NAME]... [-I DIR]... [-isystem DIR]... [-include FILE] -c SRC -o OUT.o
cc -E [the same flags] SRC                 the preprocessed text
cc [options] FILE... [-l LIB]... [-L DIR]... [-o OUT]   compile and link with musl
```

- **Taken and ignored:** the gcc flags the Makefile passes (`-m64 -ffreestanding -nostdlib -nostdinc -fno-stack-protector -fno-pic
  -mcmodel=small -mno-red-zone -mgeneral-regs-only -fno-omit-frame-pointer -fno-asynchronous-unwind-tables -W* -std=*`).
- **Errors:** `file:line: error: message`. Exit status 0 on success, 1 on an error.
- **Output:** an ELF64 relocatable object for x86-64. `c++` is the same driver for C++ ([cxx](cxx.md)).

### as

```
as -f bin|elf64 [-D NAME[=VAL]]... [-I DIR/] SRC -o OUT
```

The flags mean what nasm's mean, so `nasm -f bin -DREALHW anim.asm -o anim.bin` becomes `as -f bin -DREALHW anim.asm -o anim.bin`. `-w...` is
ignored.

### ld

```
ld -T SCRIPT [-m elf_x86_64] [--oformat binary] [-e ENTRY] OBJS... -o OUT    the kernel
ld -static [-e _start] [-L DIR]... INPUTS... -o OUT                          programs
```

`-T` takes the subset of GNU linker scripts that `kernel/linker.ld` and `compiler/linker.ld` use.

### Objects and programs

- **Objects:** ELF64 relocatable, `EM_X86_64`. Relocations as gcc `-mcmodel=small -fno-pic` emits them: `R_X86_64_64`, `PC32`, `PLT32`, `32`, `32S`.
  Sections `.text*`, `.rodata*`, `.data*`, `.bss*`, and the stack sections `kernel/pm.asm` uses. A new relocation or section kind needs the
  linker to handle it first.
- **Programs:** static ELF64 executables linked at 0x400000, entry `_start`, with the System V AMD64 process start (argc, argv, envp and auxv on
  the stack), as Linux's static programs have it. Programs make system calls with the `syscall` instruction and Linux's numbers.
