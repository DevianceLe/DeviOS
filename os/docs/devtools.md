# Developer tools

What DeviOS gives a programmer out of the box, and what you add one package at a time: its own C and C++ compiler, git, Python, bash, and editors and
tools from Alpine's catalog. There is no bundle; every tool is its own package, and every package installs live, with no restart.

| Kind | Where it comes from | Add one | Remove one |
|---|---|---|---|
| **DeviOS's own packages** | built by DeviOS from this source, on your update feed | Software > Programs, or `pkg install NAME` | `pkg remove NAME` |
| **Alpine's programs** | Alpine Linux's catalog, checked against Alpine's signatures | Software > Programs, or `apk add NAME` | `apk del NAME` |

`pkg list --available` and `apk search WORD` list what you can add. See [packages.md](packages.md) and [packages-alpine.md](packages-alpine.md).

## What comes by default

| Package | What you get | Note |
|---|---|---|
| `app-terminal` (always) | the Terminal and its commands: `ls cat cp mv rm find grep sed tr sort diff more head tail xargs which man ...`; `edit FILE` opens the Editor | `more` is the pager (`PAGER=more`, `EDITOR=edit` in `/etc/profile`) |
| `devtools` | `cc` (C and C++), `as`, `ld`, their headers, `/hello.c`, `dv-build` | DeviOS's own compiler ([compiler.md](compiler.md), [cxx.md](cxx.md)); `dv-build [PATH] [--run]` builds a file or a folder with the tools that work here ([compile-on-devios.md](compile-on-devios.md)) |
| `pkg-build` | `dvmake`, `devios-rebuild` | DeviOS builds itself ([selfbuild.md](selfbuild.md)) |
| `appkit` | DeviBuilder's tools | [appkit.md](appkit.md) |
| `net-tools` | `ip ifconfig ping host nslookup ntpdate ss netstat` | |
| `data-ca` | the certificate authorities, for HTTPS | |
| `git` | git 2.56, compiled by DeviOS | see "git" below |
| `python3` | Python 3.15, compiled by DeviOS, with its standard library | no `ssl`, `ctypes`, `sqlite3`, `lzma` or `bz2` modules; no pip |
| `base-shell` | GNU bash 5.3 | without it the Terminal runs DeviOS's own shell ([bash.md](bash.md)) |
| `src` | the source of the running release in `/usr/src` | |
| `pkg-unix-tools` | tar, gzip, xz, less, file, jq, ssh, rsync, strings and more, from Alpine | [unix-tools.md](unix-tools.md) |

**`git`, `python3`, `base-shell` and `src` are not on the install media** ([`pkg/feed-only.txt`](../pkg/feed-only.txt)), to keep them small. A drive
installed from a medium has them marked as removed, so its updates do not bring them. If `git`, `python3` or `bash` says "command not found":
`pkg install git` (or Software > Programs).

`git`, `python3` and `bash` are static programs built by DeviOS's own compiler from the sources in [`ports/`](../ports/) ([ports.md](ports.md)).

## What you can add

**DeviOS's own, off by default:**

| `pkg install ...` | What it is |
|---|---|
| `musl-dev` | the C library's headers, `libc.a` and the crt files: `cc` needs it to link a program, and says so when it is missing |
| `zlib-dev` | `zlib.h` and `libz.a`, for programs that compress |
| `dev-gnu` | gcc, g++ and the build tools from Alpine (see "The GNU toolchain" below) |
| `python3-tests` | Python's own regression tests (`python3 -m test`) |

**From Alpine** (Software > Programs, or `apk add NAME`). Each brings only the libraries it needs; the first one also brings musl's loader. A few
that are worth knowing:

| `apk add ...` | What it is |
|---|---|
| `nano` | a simple editor |
| `vim` | the editor for those who know it |
| `make` | GNU make |
| `perl` | Perl |
| `nodejs` | Node.js |
| `wget` | GNU wget (DeviOS's own `wget` and `curl` fetch files too) |

Alpine's files never replace one of DeviOS's; where both have a command, DeviOS's stays on PATH and Alpine's goes to `/usr/alpine/bin`
([unix-tools.md](unix-tools.md)). Some programs cannot run yet on DeviOS's Linux layer, among them `htop` and `tmux`
([unix-tools.md](unix-tools.md), "What does not run yet"). `gdb` and `strace` run: `pkg install dev-debug` brings both, and `cc -g`
writes the debug information gdb reads. The running kernel itself is debugged with gdb through kgdb (`pkg install kgdb`, then
`dv-kgdb on`; off until then, and only until the next restart).

## git

What works: repositories in your own folders, on a USB stick or on a shared drive. The self-build's `git-check` runs `init`, `add`, `commit`, `log`,
`diff`, `status`, `branch` and `checkout` in DeviOS; the other built-in commands (`clone` from a folder, `merge`, `rebase`, `stash`, `tag`, `bisect`,
`blame`, `gc` ...) are in the same program but were not tried one by one.

`/etc/gitconfig` (from [`ports/git/gitconfig`](../ports/git/gitconfig)) sets:

- `core.editor = dv-editor`: `git commit` without `-m` opens the Editor app and waits until you close its window. DeviOS has no `vi`, git's default,
  and the Terminal's `edit` returns at once, so it cannot be git's editor. Without the desktop (the Rescue Terminal) use `git commit -m "message"`.
- `core.pager = more`. The Terminal sets `PAGER=more` anyway; this covers places where nothing sets it.
- `init.defaultBranch = main`.

Your own `~/.gitconfig` wins, for example `git config --global core.pager less` (`less` comes with `pkg-unix-tools`).

What does not work yet:

- **`https://` and `http://` remotes** (GitHub, GitLab ...): DeviOS's git is built without curl and OpenSSL, so it has no `git-remote-https`.
  Alpine's git, which has it, is not installed by `apk`, because DeviOS's git provides `git` (`/etc/apk/devios-provides`).
- **`git@...` (ssh) remotes** need `ssh` (`openssh-client-default`, part of `pkg-unix-tools-net`); not tried yet.
- **Commands that git writes as shell scripts:** `git submodule`, `git mergetool`, `git filter-branch`, `git request-pull`, `git quiltimport`, and
  octopus merges. They need git's shell helpers in `/usr/libexec/git-core`, which are not installed.
- `git send-email`, `git svn`, `git cvsimport` (Perl), `gitk` and `git gui` (Tcl/Tk).

## Compiling your own program

The easy way is `dv-build FILE-OR-FOLDER [--run]`: it picks the compilers that work and says what is missing ([compile-on-devios.md](compile-on-devios.md)).
By hand:

```sh
pkg install musl-dev         # once: the C library for linking
cc -O2 -o hello /hello.c
./hello
cc -O2 -Wall -pthread -o server main.c net.c -lm
make CC=cc                   # an ordinary Makefile; configure scripts that honour CC= too
```

`cc` (C) and `c++` (C++) compile ordinary programs against the C library with no special flags. Programs are static (`-static` is implied);
everything is in `/usr/lib/libc.a`, so `-lm`, `-lpthread`, `-ldl` and `-lrt` are accepted and change nothing. DeviOS runs them on its Linux layer.

- **gcc's flags** that Makefiles pass are taken: `-O0` to `-O3`, `-Os`, `-g`, `-W...`, `-std=...`, `-f...`, `-m...`, `-D`, `-U`, `-I`, `-iquote`,
  `-isystem`, `-include`, `-L`, `-l`, `-Wl,...`, `-Xlinker`, `-pthread`, `-static`, `-s`, `-pie`, `-pipe`, `-c`, `-o`, `-E`, `-P`, `--param`.
  Those that mean nothing here are ignored (`-fPIC`, `-march=...`, `-flto` ...); `-pie` gives a static program all the same; `-shared` and `-r`
  are errors (no shared libraries yet).
- **make's dependencies:** `-MD` and `-MMD` (a `.d` file beside the object, or `-MF FILE`), `-MT`, `-MQ`, `-MP`, and `-M` or `-MM` (to standard
  output, several files at once: `cc -MM *.c > .depend`). `-MM` and `-MMD` leave the system headers out.
- **For build scripts:** `cc -dumpmachine` (`x86_64-linux-musl`), `-dumpversion`, `-print-prog-name=ld`, `-print-file-name=libc.a`, `-v`,
  `--version`.
- **The language:** C11 with GNU extensions ([c-dialect.md](c-dialect.md)). `long double` is 8 bytes, as DeviOS's C library has it;
  `<stdatomic.h>`, `_Generic`, threads, sockets, `getopt`, `dirent`, `regex`, `glob`, `fork` and `exec`, and `mmap` all work. **Not yet:**
  `_Complex` (`<complex.h>`, `<tgmath.h>`), shared libraries and `dlopen`. `__GNUC__` is not defined, so code that needs gcc's extensions by that
  name takes its plain C path.
- Tried with: math, strings, threads with atomics, sockets, time, a two-file Makefile project with `-MMD -MP`, zlib's
  `./configure && make && make test`, and the SQLite amalgamation.

How DeviOS builds itself, and how to rebuild one part, is in [selfbuild.md](selfbuild.md).

## The GNU toolchain: gcc, g++, cmake, ninja, meson, autotools (package dev-gnu)

`pkg install dev-gnu` (or Software) is all it takes. It brings, from Alpine's catalog: `gcc` and `g++` 15.2 (with make, binutils, patch and
file), `cmake`, `ninja` (Alpine's samurai), `meson`, `autoconf`, `automake`, `libtool`, `pkg-config` (pkgconf), `pip3`, GNU `sed` and `gawk`:
about 70 MB to download, with perl and Python 3.14. Then, in a new Terminal:

| What | How |
|---|---|
| C, C++ | `gcc -O2 -o hello hello.c -lm`, `g++ -O2 -o hello hello.cpp`; `-static` works too |
| cmake and ninja | `cmake -B build -G Ninja && cmake --build build` |
| meson | `meson setup build && ninja -C build` |
| autotools | `./configure && make && make install`; `autoreconf -fi` for a tree from git |
| pip | `pip3 install NAME` (for `python3.14`, into `~/.local`); `python3.14 -m venv DIR` for a project of its own |
| a Makefile that calls `cc`, `as`, `ld` or `sed` by name | `dv-gnu make`; `dv-gnu` alone opens a shell where they are GNU's |

How it fits beside DeviOS's own compiler (`cc`, `c++`, `as` and `ld` of `devtools` stay what they are; the self-build uses them):

- **The C library.** gcc needs Alpine's musl-dev (with an 80-bit `long double`), while `/usr/include` and `/usr/lib/libc.a` are DeviOS's
  (`long double` the same as `double`, for `cc`). dev-gnu puts Alpine's musl-dev into gcc's own folder, `/usr/x86_64-alpine-linux-musl/`, which
  gcc searches first and DeviOS's cc never does. `apk add build-base` never puts Alpine's musl-dev over DeviOS's. Other Alpine `-dev` packages
  (`apk add zlib-dev` ...) go to `/usr/include` and `/usr/lib` as usual, and gcc finds them.
- **The environment.** `/etc/profile` reads [`gnu-env.sh`](../tools/gnu/gnu-env.sh) when dev-gnu is there: `CC=gcc`, `CXX=g++` (cmake, meson and
  make's rules would take DeviOS's `cc` otherwise) and `CONFIG_SITE`. A value you set yourself stays. DeviOS's own tools (dvmake,
  devios-rebuild, DeviBuilder's app builds) do not read `CC`.
- **./configure.** [`config.site`](../tools/gnu/config.site) names the build type (`x86_64-pc-linux-musl`: DeviOS's `uname` says "DeviOS", which
  no `config.guess` knows), and while configure runs it puts GNU sed and GNU's `cc`, `c++`, `as`, `ld` and `ar` first on PATH (DeviOS's own sed is
  too small for `config.status`).
- **Python.** Alpine's meson and pip are Python 3.14 programs, and `/usr/bin/python3` is DeviOS's 3.15. dev-gnu's `meson` and `pip3` run them
  with `python3.14`; `python3` stays 3.15.
- The package's files are made by [`tools/alpine/gnupkg.py`](../tools/alpine/gnupkg.py), which checks each one against Alpine's signed index.

Known gaps: GNU grep (`apk add grep`) fails on DeviOS when its output is `/dev/null`, which configure scripts do, so dev-gnu keeps DeviOS's grep
for them; a Makefile that tests `uname -s` for `Linux` sees `DeviOS` (cmake says Linux); `make -j` warns about its jobserver (no named pipes) and
goes on; GNU tar says "Cannot change mode" on the folders it unpacks (the files are there).

## Processors without AVX

DeviOS's own tools are plain x86-64: `git`, `python3`, `bash`, `cc`, `as`, `ld` and `dvmake` contain no AVX instruction. Alpine builds its packages
for plain x86-64 too.
