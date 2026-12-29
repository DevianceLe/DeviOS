# Building DeviOS

Most of this page builds the web version, in [`system/`](../system/). The full system for real PCs is in [`os/`](../os/README.md) and has a
build of its own: [The full system](#the-full-system). Once it runs, DeviOS can also compile programs, and itself, on its own:
[Compiling inside DeviOS](#compiling-inside-devios).

- [What you need](#what-you-need)
- [The short version](#the-short-version)
- [make targets](#make-targets)
- [What happens in which order](#what-happens-in-which-order)
- [Changing the system](#changing-the-system)
- [Changing the emulator](#changing-the-emulator)
- [Doom](#doom)
- [Kernel options](#kernel-options)
- [Looking into a disk](#looking-into-a-disk)
- [Problems](#problems)
- [The full system](#the-full-system)
- [Compiling inside DeviOS](#compiling-inside-devios)

## What you need

64-bit Linux on an x86-64 PC, with `gcc`, `binutils`, `nasm`, `make` and Python 3. Nothing is downloaded, and nothing needs root.

To only try a changed web page or run the finished one, Python 3 alone is enough.

## The short version

```bash
make -C system -j8 page
python3 emulator/serve.py docs
```

Then open http://127.0.0.1:8020/. After a change, build again and reload the page. The server can keep running.

## make targets

In `system/`:

| Command | Result |
|---|---|
| `make` | `build/image/kernel.bin` and `build/image/rdisk.bin` |
| `make page` | The same, then copies both to `image/` and writes `docs/index.html` |
| `make page WAD=/path/to/doom1.wad` | The same, and `docs/doom.bin`. Needs `doom/dv-doom` first |
| `make clean` | Deletes everything that was built in `system/` |
| `make kernel/mod/net.ko` | One module |
| `make build/apps/dvsh` | One program |

In `doom/`: `make` builds `dv-doom`, `make clean` deletes it.

`make page` replaces files that are part of the repository: `image/kernel.bin`, `image/rdisk.bin` and `docs/index.html`.

## What happens in which order

All steps are in [system/Makefile](../system/Makefile).

1. **`kernel/kabi.h`**: [tools/kabi.py](../system/tools/kabi.py) calculates the [hash](kernel.md#modules) of the module interface.
2. **`kernel/panic_art.c`**: the picture of the panic screen, made from [tools/art/panic.png](../system/tools/art/panic.png).
3. **Add-ons**: each is one object file. The ones the start needs before there are files (the boot animation, the panic screen, the disk in
   memory, keyboard and mouse) go into the kernel.
4. **`kernel.elf`**: linked twice. [tools/mksyms.py](../system/tools/mksyms.py) puts a table of all functions into the second one.
5. **`kernel.bin`**: the same without the ELF parts.
6. **Programs**: compiled and linked into `build/apps/`.
7. **The disk**: [mkimg.py](../system/mkimg.py) puts all files into `build/image/root`, and
   [tools/mkmanifest.py](../system/tools/mkmanifest.py) turns that folder into `rdisk.bin`.
8. **The page**: [pack.py](../emulator/pack.py) joins system and emulator.

## Changing the system

| You want to | Look at |
|---|---|
| Add a program | [programs.md](programs.md#a-first-command) |
| Add a kernel module | [kernel.md](kernel.md#a-small-module) |
| Add files to the disk | [programs.md](programs.md#adding-files-without-changing-the-source) |
| Change a command | [user/term/](../system/user/term/): `cmd_file.c`, `cmd_text.c`, `cmd_sys.c` |
| Add a command to the shell program | The same files, and the name in `COMMANDS` in [mkimg.py](../system/mkimg.py) |
| Change the desktop | [user/shell/](../system/user/shell/), [user/comp/](../system/user/comp/) |
| Change the text of the start page | [data/usr/share/www/](../system/data/usr/share/www/) |
| Change the build's name and number | The line with `devios-release` in [mkimg.py](../system/mkimg.py) |

`make` notices changed source files, headers and files in `data/`.

Rules of the source:

- No floating point, in the kernel and in programs. The compiler stops with an error if you use it.
- The kernel has no C library. Use the functions in [klib.h](../system/kernel/klib.h).
- Kernel code must not wait in a loop. It runs one task at a time, so everything else would stand still. Use the functions in
  [task.h](../system/kernel/task.h).

## Changing the emulator

No system build is needed:

```bash
python3 emulator/pack.py image docs/index.html
```

## Doom

```bash
make -C doom
make -C system page WAD=/path/to/doom1.wad
```

The level data `doom1.wad` is not a file of its own in this repository. You need the shareware version.

`docs/doom.bin` fits exactly one disk. After any change to the system, build it again too. Otherwise the page starts without Doom.

## Kernel options

`WEB_CMDLINE` sets the content of `/etc/devios/cmdline`. `make` doesn't notice that it changed, so delete the disk first:

```bash
rm -f system/build/image/rdisk.bin
WEB_CMDLINE='loglevel=7 ui.open=terminal' make -C system page
```

[kernel.md](kernel.md#command-line-options) lists the options, and says which of them work in this edition.

## Looking into a disk

`system/build/image/root/` has every file of the last disk, as normal files.

In the running system: `ls -lR / | more`, or Files.

## Problems

| What you see | Reason |
|---|---|
| `nasm: not found` | Install `nasm` |
| `pack.py` ends with an error, but there is a page | The page is larger than 2 MiB. It works; the limit is only a reminder |
| Doom is missing | `doom.bin` is for another disk: [build it again](#doom). Or the address has `doom=0`, or you opened the file without a web server |
| The page opened as a file (`file://`) works, but has no Doom and no real websites | Use the [local server](emulator.md#the-local-server) |
| `Address already in use` | Another server has the port. Give another number: `serve.py docs 9000` |
| A program stops at once, and `dmesg` shows an invalid instruction | It was compiled with SSE. Add `-mgeneral-regs-only` |
| `modload` refuses a module | It was built for another kernel. Build both together |
| The desktop doesn't come up | Open the page with `?log` and read `devios.log` |
| Old code still runs | Reload the page without the cache (Ctrl+Shift+R) |

## The full system

On 64-bit Linux with `gcc`, `binutils`, `nasm`, `make`, `git` and Python 3, and QEMU to try it:

```bash
cd os
make -j4 image
qemu-system-x86_64 -enable-kvm -cpu host -smp 4 -m 4G -vga std \
    -drive file=devios.img,format=raw,if=ide,snapshot=on \
    -nic user,model=e1000 -device intel-hda -device hda-duplex
```

`make image` takes about a minute and makes `devios.img`, a disk with everything on it. The file looks 3 GB large but takes about 30 MB. The
desktop is up after a few seconds; with `snapshot=on` what you change is gone after a restart.

| Target | Result |
|---|---|
| `make image` | `devios.img`, to start and try |
| `make install-image` | `devios-install.img`: **erases the first SATA drive of whatever computer starts from it**, without asking, and installs DeviOS there |
| `make ask-image` | `devios-ask.img`: asks on the screen which drive, and whether DeviOS goes beside the system there or takes all of it |
| `make efi` | `boot/efi/devios.efi`, which starts DeviOS on a UEFI computer |
| `make kernel/kernel.bin`, `make modules`, `make apps` | the kernel's core, the add-ons, the programs |
| `make compiler/hostcc` | DeviOS's own C and C++ compiler as a Linux program |

[os/docs/building.md](../os/docs/building.md) has every target, and [installing.md](../os/docs/installing.md) every way of putting DeviOS on a
drive, with what each one erases and the way back. **Make a backup first.**

The rules of the source are the web version's, with one change: programs may use floating point, the kernel still may not
([kernel-conventions.md](../os/docs/kernel-conventions.md)). Every program must run on processors without AVX.

## Compiling inside DeviOS

The full system carries its own compiler, assembler, linker and build tool, and with them it compiles itself, kernel included
([selfbuild.md](../os/docs/selfbuild.md)). The package `src` puts the source of the running release into `/usr/src`, `pkg-build` brings the
build tool, and `devios-rebuild` builds it there.

For your own programs:

| You want | Run |
|---|---|
| Build a file or a project, whatever kind it is | `dv-build PATH [--run]`: it picks the compilers that work and names what is missing |
| C or C++ by hand | `cc` and `c++`, DeviOS's own, with gcc's usual flags; `pkg install musl-dev` once for linking |
| gcc, g++, cmake, meson, ninja, the autotools | `pkg install dev-gnu`, then a new Terminal |
| Go, Rust, Node | `apk add go`, `apk add cargo`, `apk add nodejs npm` |
| An app with a window | `appkit new NAME`, `appkit build`, `appkit run`, or ask DeviBuilder |

[programs.md](programs.md#compiling-on-devios) has the details and the traps (no named pipes for `make -j`, `bash ./configure`, no AVX), and
[compile-on-devios.md](../os/docs/compile-on-devios.md) all of `dv-build`.
