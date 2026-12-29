# DeviOS rebuilds itself

DeviOS can build itself from its own source, inside DeviOS, with its own tools: its compiler, assembler, linker and archiver, and its own build
tool, `dvmake`, which reads the build file `build.dv`. No PC, gcc, make or shell takes part; the only Python scripts in the build (git's
header generator and Python's own check) run on the Python that the build has just made. This document is for
people who want to rebuild their installed system, or change the build. Changing single parts of the system in a friendlier way is
[self-kit.md](self-kit.md); building on a PC is [building.md](building.md).

## Rebuilding your system

The package `src` puts the source of your release on the disk as `/usr/src/devios.tar`, and `pkg-build` brings the build tool. Then:

```bash
devios-rebuild                    # build /usr/src; nothing is installed
devios-rebuild -j 4               # up to 4 compilers at once
devios-rebuild --install          # build, then write the result to this drive and ask about a restart
devios-rebuild --install --restart
```

- `devios-rebuild` unpacks `/usr/src/devios.tar` into `/usr/src` when the tarball has changed since the last time (its SHA-256 is kept in
  `/usr/src/.devios-tar.sha256`) or when `build.dv` is missing. `--src DIR` builds another source tree.
- The log goes to `build.log` in the source tree. A failure names the step and the reason. At the end it lists every output and where it
  goes on the disk.
- The release's source has no `data/` folder (the system's own files: pictures, fonts, settings). For a rebuild, the installed files stand in
  for it.
- **`--install`** copies the new boot code and kernel to `/boot` (`mbr.bin`, `stage2-disk.bin`, `kernel.bin`), installs every output that
  has a place on the disk (programs in `/usr/bin` get mode 0755), writes the boot area with `bootinstall`, and sets `/etc/devios-release` to
  `build=rebuilt-` and the first 12 hex digits of the new kernel's SHA-256. The new system starts at the next restart. `--restart` restarts at
  once; otherwise a terminal asks "Restart now to start the new build? [y/N]".
- `-n` only shows what would be done. `--only STEP` runs one step.

`dvmake` is the same program under its other name: it runs any build file.

```bash
dvmake -C /usr/src                       # build.dv in that folder
dvmake -C /usr/src --only kernel-c -j 4  # one step
dvmake -f my.dv CC=cc PORT_OPT=-O2       # another file; variables on the command line win
```

Building the whole system takes a while; the second time, only what changed is compiled again.

## How it works

### Two generations of the toolchain

The first steps build the tools twice:

1. **`tools`**: generation 1 of the compiler, assembler, linker, archiver and `dvtar`, compiled and linked by the tools that run the build
   (`CC`, `AS` and `LD`, by default the installed `cc`, `as` and `ld`).
2. **`tools2`**: generation 2, the same sources compiled and linked by generation 1. Generation 2 builds everything else. Its results are
   `compiler/cc64.bin`, `as.bin`, `ld.bin` and `ar.bin`, installed as `/usr/bin/cc`, `as`, `ld` and `ar`, and `dvtar` as `/usr/bin/dvtar`.

Generation 2 is the fixed point: the compiler built by itself gives the same compiler again. So whatever compiler started the build, an
unchanged source gives, byte for byte, the same system. `SELFHOST=0` skips generation 2 and builds the rest with generation 1.

### The steps

| Step | What it makes |
|---|---|
| `tools`, `tools2` | the toolchain, as above |
| `headers` | the compiler's headers, `/usr/lib/cc/include` |
| `boot` | the boot sector and the stage 2 variants, assembled by DeviOS's `as` |
| `kernel-gen` | the kernel's generated sources: the panic picture and an empty symbol table, by dvmake's built-ins instead of Python scripts |
| `modules` | the kernel's add-ons, `/lib/modules/<KABI>/<name>.ko` ([addons.md](addons.md)) |
| `kernel-c`, `kernel-asm`, `kernel-link` | the kernel: its C with the kernel's flags, its assembly, the link with `kernel/linker.ld`, repeated until the symbol table inside it settles |
| `core-patch` | `selfbuild/kobj.tar`, the core's objects for a later live patch, and, given the previous release's as `PREV=`, the live patch from it to this build ([core-swap.md](core-swap.md)) |
| one step per group of programs | the desktop, the shell, the compositor, the apps, the terminal, sound, the network daemons, the installer, the build tool itself and so on |
| the ports | musl, zlib, Python, git and bash ([ports.md](ports.md)), when their tarballs are there |
| `cxxrt` | the C++ library, `/usr/lib/cc/libcxx.a`, once musl is built ([cxx.md](cxx.md)) |
| `packages` | last: a manifest for every `pkg/<name>.pkg` with the sizes and SHA-256 of the files this build made, and `selfbuild/packages.txt` ([packages.md](packages.md)) |

### One build, two build files

On the PC, `make` reads the `Makefile`. In DeviOS, `dvmake` reads `build.dv`. They describe the same build, and they cannot drift apart:
`build.dv` starts with `include Makefile`, which takes the Makefile's variables (the lists of objects, the flags) and skips its rules. A new
file in a list of the Makefile is built in DeviOS too.

The bytes differ, though: `make` on a PC compiles with gcc, `dvmake` in DeviOS with DeviOS's own compiler. What is the same is the source and
the flags.

### The build language

`dvmake` reads make's variable language and a few directives of its own. The full description is at the top of
[`user/build/dvmake.h`](../user/build/dvmake.h).

- **Variables:** `=`, `:=`, `+=`, `?=`, `$(V)`, `${V}`, `$(V:a=b)`, `$$`. Variables given on the command line win.
- **Functions:** `wildcard`, `sort`, `foreach`, `if`, `filter`, `filter-out`, `addprefix`, `addsuffix`, `patsubst`, `subst`, `notdir`,
  `basename`, `dir`, `strip`, `firstword`, `words`. `$(shell ...)` is always empty: there is no shell.
- **Conditionals:** `ifeq`, `ifneq`, `ifdef`, `ifndef`, `else`, `endif`.
- **`include` and `-include`:** a `.dv` file is a build file; any other file (the Makefile, `mk/*.mk`) is read for its variables only. A name
  may end in a `*` pattern.
- **Directives:**

  | | |
  |---|---|
  | `step NAME` | starts a step; each finished step is reported |
  | `need PROG...` | the step needs these programs; without them it fails |
  | `run PROG ARG...` | runs a program; a non-zero exit fails the step. Words are passed as they are, without shell quoting |
  | `cd DIR` | the folder later runs use, relative to the tree |
  | `for V in WORDS ... end` | the lines between, once per word |
  | `repeat N ... end` | the lines between, until the kernel's symbol table has settled, at most N times |
  | `uptodate OUT IN...` | inside `for`: skip the rest of this pass when OUT is newer than every IN |
  | `output REPO DISK` | declares an output and where it goes on the disk (`-`: nowhere) |

- **Built-in commands** (no program runs): `mkdir`, `rm`, `cp`, `chmod +x`, `echo`, `write FILE TEXT`, `cmp A B`; and for the system's own
  build `elf2bin` (the flat image of an ELF, as `objcopy -O binary` makes it), `kmax` (the kernel against stage 2's size limit), `ksyms`
  (the kernel's symbol table), `panicart` (the panic picture), `kabi` (the core's ABI hash), `tar`, `dvpatch` (live patches) and
  `packages` (the manifests).

With `-j N`, a `for` loop whose body is only `uptodate` and `run` lines starts up to N of its programs at once, on this computer's
processors. The ports' steps keep their outputs in `selfbuild/pkgcache/`: a port step whose lines have not changed takes them from there
instead of compiling again.

### The sources

| File | What it is |
|---|---|
| [`build.dv`](../build.dv) | the build file of the whole system |
| [`user/build/dvmake.c`](../user/build/dvmake.c), [`dvmake.h`](../user/build/dvmake.h) | the build language: portable C that knows nothing about the system it runs on, only a table of host calls |
| [`user/build/dvbuild.c`](../user/build/dvbuild.c) | the program: those host calls over DeviOS's files and processes, the parallel runs, `devios-rebuild` and its `--install` |
| [`user/build/dvpatch.c`](../user/build/dvpatch.c) | the live patch maker behind the `dvpatch` built-in |
| [`ports/ports.dv`](../ports/ports.dv) | the ports' steps, included at the end of `build.dv` |

`make dvmake` builds the program from the PC, `mk/buildtool.mk` has its lines, and the package `pkg-build` installs it as `/usr/bin/dvmake`
and `/usr/bin/devios-rebuild` (one program; the name it is started by picks the mode).

## Changing the build

- **A new source file** in a list of the Makefile (or of an `mk/*.mk` file) is picked up by both builds.
- **A new program** needs lines in the Makefile (or an `mk/*.mk` file) and a step in `build.dv` that compiles, links and declares it with
  `output`. Copy a small step, for example `tasks` or `solitaire`.
- **Keep the order:** a step can only use what earlier steps made. `packages` must stay last, because it hashes the files.
- **Check both ways:** `make` on the PC must still work, and so must a rebuild inside DeviOS.

## Limits

- The release's source carries no `data/`; a rebuild takes the installed system's files for it.
- A rebuilt system says `build=rebuilt-...`, not a release number.
- `--standin` (steps whose tools are missing take prebuilt files from `/usr/lib/selfbuild/standin`) is for testing the build; a system built
  with stand-ins is not really self-built.
