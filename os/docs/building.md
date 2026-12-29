# Building DeviOS

This guide is for building DeviOS from this repository: on a 64-bit Linux computer with the usual tools, or inside DeviOS with its own compiler.
It says what to install, which `make` targets there are and what they make, how to try the result in QEMU, where the ported programs' sources
come from, and how to start a program of your own. Putting DeviOS on a drive is in [installing.md](installing.md).

## What you need

A 64-bit Linux with:

- `gcc` and `binutils` (`ld`, `objcopy`, `readelf`),
- `nasm`, `make`, `git`,
- Python 3 (the build's scripts use its standard library only),
- `qemu-system-x86_64` to try it, and `curl` if you want the ports' sources.

No cross compiler is needed: the kernel and the programs are built by the host's `gcc` with flags that make freestanding x86-64 code, and every program is
a static ELF64 file on Linux's system calls.

## Build it

```bash
git clone https://github.com/DevianceLe/DeviOS.git
cd DeviOS/os
make -j4 image
```

That takes about a minute and makes `devios.img`, a disk with everything on it: the boot code, the kernel, its add-ons, the desktop, the programs,
DeviOS's own C compiler, and the files of `data/`. The file is sparse: it looks 3 GB large but takes only the room of what is in it.

## The make targets

| Target | What it makes |
|---|---|
| `image` | `devios.img`, the disk you start and try. DeviOS runs from it with changes kept in memory |
| `install-image` | `devios-install.img`: a medium that **erases the computer's SATA drive without asking** and installs DeviOS there ([installing.md](installing.md)) |
| `ask-image` | `devios-ask.img`: a medium that asks on the screen which drive, and whether DeviOS goes beside the system there or takes all of it ([shared-drive.md](shared-drive.md)) |
| `efi` | `boot/efi/devios.efi`, which starts DeviOS on a UEFI computer ([`boot/efi/README.md`](../boot/efi/README.md)) |
| `kernel/kernel.bin` | the kernel's core, with its boot add-ons inside; the build fails when it is bigger than stage 2 can load |
| `modules` | the add-ons, `kernel/mod/<name>.ko`, and `kernel/mod/outputs.txt` (where each goes: `/lib/modules/<ABI>/<name>.ko`) |
| `apps` | every program, in `build/apps/`; the commands that are small scripts in `build/<group>/bin/` |
| `dv-compositor`, `dv-shell`, `dv-term`, `dv-settings`, `dv-software`, `dv-install`, `dvmake`, ... | one program or group of programs; the names are in `mk/<name>.mk` |
| `appkit` | `/usr/bin/appkit` and `build/appkit/libapp.a`, the kit that builds apps ([appkit.md](appkit.md)) |
| `compiler/hostcc` | DeviOS's C and C++ compiler as a Linux program ([compiler.md](compiler.md)) |
| `compiler/hostas`, `compiler/hostld`, `compiler/hostar` | its assembler, linker and archiver as Linux programs ([assembler-linker.md](assembler-linker.md)) |
| `compiler/cc64.bin`, `compiler/as.bin`, `compiler/ld.bin`, `compiler/ar.bin` | the same four as DeviOS programs: `/usr/bin/cc`, `as`, `ld`, `ar` |
| `cxxrt` | the C++ library and runtime, built on the PC by DeviOS's own compiler; it needs musl's headers and library as the ports build leaves them (`CXXRT_MUSL=`) ([cxx.md](cxx.md)) |
| `anim-memdisk.bin` | the stage 2 for a start from memory (MEMDISK), used by `tools/mkmemdiskimg.sh` |
| `clean` | removes the kernel's and the compiler's objects |

Some variables:

- `make KCC=hostcc ...` compiles every kernel C file with DeviOS's own compiler instead of `gcc`. `kernel/.kcc` remembers the choice, so a switch rebuilds
  every kernel object.
- `make ASM=$PWD/compiler/hostas LD=$PWD/compiler/hostld ...` assembles and links the boot code and the kernel with DeviOS's own assembler and linker.
- `CXXRT=0`: build.dv's step `cxxrt` builds no C++ library, and DeviOS carries none.

**How the build is laid out:** `Makefile` has the kernel's core, the compiler and the shared flags; `kernel/mk/lead-modules.mk` lists the add-ons;
`mk/lib.mk` the sources programs share and the rules every program is built with; `mk/<name>.mk` one program or group each. A new source file goes into its
list there, and `build.dv` reads the same lists ([kernel-conventions.md](kernel-conventions.md)). `tools/mkimage.py` puts the image together: everything in
`data/`, every program in `build/`, the add-ons by `kernel/mod/outputs.txt`, and the compiler with its headers; its first lines say what goes where.

### What comes out

| File | |
|---|---|
| `boot.bin`, `anim.bin`, `anim-disk.bin` | stage 1 (the boot sector), stage 2 of the image, and stage 2 of an installed drive |
| `kernel/kernel.bin`, `kernel/kernel.elf` | the core, flat and with symbols |
| `kernel/mod/*.ko` | the add-ons |
| `build/apps/*` | the programs (`dv-compositor`, `dv-shell`, `dv-files`, ...) |
| `boot/efi/devios.efi` | the UEFI starter |
| `devios.img`, `devios-install.img`, `devios-ask.img` | the disks |

## Try it in QEMU

```bash
qemu-system-x86_64 -enable-kvm -cpu host -smp 4 -m 4G -vga std \
    -drive file=devios.img,format=raw,if=ide,snapshot=on \
    -nic user,model=e1000 -device intel-hda -device hda-duplex
```

- The desktop is up after a few seconds. With `snapshot=on` everything you change is gone after a restart; leave it out and the image keeps what DeviOS
  writes to it.
- `-nic user,model=e1000` gives it QEMU's network with an Intel card DeviOS has a driver for; `intel-hda` and `hda-duplex` give it sound.
- <kbd>F1</kbd> compiles `/hello.c` with DeviOS's own compiler, runs it and tells you how it went. In the Terminal `help` lists the commands and `man ls`
  explains one.
- Without KVM (`-enable-kvm -cpu host`), QEMU works too, much slower.
- `-m` below 2G is too little.

To start an image the way a computer with UEFI does, see [`boot/efi/README.md`](../boot/efi/README.md). Installing into a virtual drive is in
[installing.md](installing.md).

## Building inside DeviOS

DeviOS can build itself with its own compiler, assembler and linker. `build.dv` is the build file for that: it says the same build as the `Makefile` in
DeviOS's terms, and takes its lists and flags from the `Makefile` itself (`include Makefile` reads only its variables), so the two cannot drift. The
tool that runs it is `dvmake` ([`user/build/dvmake.h`](../user/build/dvmake.h) describes its language: make's variables and functions, plus `step`, `run`,
`for`, `uptodate`, `output` and a few built-ins in place of the PC's Python scripts).

1. Put the source tree into DeviOS, for example from a USB stick, into a folder of your own such as `/home/user/devios`.
2. In the Terminal: `dvmake -C /home/user/devios -j 4`, or one step with `--only STEP` (`-n` shows what would run).
3. The results lie in the tree as on the PC; the `output` lines of `build.dv` say where each one goes on the disk.

`devios-rebuild [--install] [--restart]` does the same with DeviOS's own source in `/usr/src` (the package `src`, unpacked from `/usr/src/devios.tar`) and
with `--install` writes the result onto the installed drive. An image you build from this repository has no `/usr/src`.

The steps of `build.dv`, in order: `tools` (the compiler, assembler, linker and archiver, built by the tools there are), `tools2` (the same rebuilt with
themselves; the second generation builds the rest), `headers`, `boot`, `kernel-gen`, `modules`, `kernel-c`, `kernel-asm`, `kernel-link`, `core-patch`,
then the programs (`apps`, `term`, `shell`, `compositor`, `software`, `recovery`, `sound`, `install`, ...), `build` (dvmake itself), and `packages` last,
which writes each package's manifest. The ports follow when their sources are there.

The same source gives other bytes inside DeviOS than on the PC, because the PC uses `gcc`. Details, and how the build makes a live patch of the core:
[selfbuild.md](selfbuild.md), [self-kit.md](self-kit.md).

## The ports

Five programs from elsewhere are built from their untouched release archives by DeviOS's own tools, inside DeviOS: musl (the C library), zlib, Python,
git and bash. Their rules are in `ports/<name>/`, and `ports/ports.dv` is included at the end of `build.dv`. **Only the build inside DeviOS uses them;**
`make` on the PC does not.

The archives are not in this repository. `ports/sources.txt` pins each one as `FILE SHA256 BYTES URL`, and

```bash
ports/fetch.sh
```

downloads them from their official addresses into `ports/dl/` and checks the SHA-256 of each; a file that does not match is deleted. Copy `ports/dl/` along
with the tree into DeviOS. A port whose archive is missing is skipped with a message, so the rest builds as before. DeviOS's own `dvtar` checks the SHA-256
again before it unpacks. [ports.md](ports.md) says what each port gives and how it is built.

## A program of your own

- **An app with a window, in C or Python:** the kit. Inside DeviOS, `appkit new hello`, `appkit build hello`, `appkit run hello`, and `appkit add hello` puts
  it into the Start menu. What an app looks like is in [`apps/appkit/guide.md`](../apps/appkit/guide.md), with examples beside it; the kit itself in
  [appkit.md](appkit.md). DeviBuilder writes such apps from a sentence ([devibuilder.md](devibuilder.md)).
- **A program like DeviOS's own**, on the full toolkit: a `main` around `ui_init` and `ui_run`, and a line in `mk/apps.mk` ([toolkit.md](toolkit.md)).
- **C and C++ in the Terminal:** `cc` and `c++` are there ([devtools.md](devtools.md), [c-dialect.md](c-dialect.md)).
- **A Linux program** runs as it is ([linux-programs.md](linux-programs.md)).

## Limits

- There are no tests in this repository.
- Programs that are not DeviOS's own (Firefox, Chrome and the other recipes, Alpine's packages) are not in the image: they are fetched from their official
  sources when you install them ([apps.md](apps.md)).
- An image built here has no update key (no updates until you make [your own feed](update-contract.md)), no `/usr/src`, and no drive check in Recovery
  ([ext4-root.md](ext4-root.md)).
