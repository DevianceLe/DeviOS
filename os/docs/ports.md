# Ports: musl, zlib, Python, git and bash, built by DeviOS itself

DeviOS builds a few well-known programs from their unchanged upstream source, inside DeviOS, with its own compiler, assembler, linker and
archiver. They give DeviOS a C library for your own programs, Python, git and bash. This document says what you get, how they are built and
what is left out. It is for people who want to use them, and for people who want to port something else the same way.

## What you get

| Port | Version | What DeviOS gets | Package | Recipe |
|---|---|---|---|---|
| musl | 1.2.6 | the C library: its headers in `/usr/include`, `/usr/lib/libc.a`, `crt1.o crti.o crtn.o`, empty `libm.a`, `libpthread.a` and friends | `musl-dev` | `ports/musl/musl.dv` |
| zlib | 1.4 | `zlib.h`, `zconf.h`, `/usr/lib/libz.a`, and zlib's test programs as `/usr/bin/zlib-example`, `zlib-minigzip`, `zlib-infcover` | `zlib-dev` | `ports/zlib/zlib.dv` |
| Python | 3.15.3 | `/usr/bin/python3` and the standard library in `/usr/lib/python3.15`; the regression tests separately | `python3`, `python3-tests` | `ports/python/python.dv` |
| git | 2.56.1 | `/usr/bin/git`, for your own folders | `git` | `ports/git/git.dv` |
| bash | 5.3 with its 20 official patches | `/usr/bin/bash` ([bash.md](bash.md)) | `base-shell` | `ports/bash/port.dv` |

All of them are static ELF64 programs on Linux's system call numbers, like every program DeviOS builds. `python3`, `git` and bash are
installed by default; `musl-dev`, `zlib-dev` and `python3-tests` when you ask for them ([packages.md](packages.md)):

```bash
pkg install musl-dev            # then cc links programs against the C library
pkg install zlib-dev            # cc prog.c -lz -o prog
pkg install python3-tests       # python3 -m test
```

**musl** is what `cc` links against ([compiler.md](compiler.md)): `cc hello.c -o hello` needs it, and so does C++. `long double` is
`double` in this build (the compiler's `-mlong-double-64`), and `libm.a`, `librt.a`, `libpthread.a`, `libcrypt.a`, `libutil.a`,
`libxnet.a`, `libresolv.a` and `libdl.a` are empty, as in every musl: everything is in `libc.a`.

**Python** has these modules built in (there are no shared modules): everything of Python's bootstrap set, plus `_asyncio`, `array`,
`_bisect`, `_csv`, `_heapq`, `_json`, `_lsprof`, `_math_integer`, `_pickle`, `_queue`, `_random`, `_struct`, `_zoneinfo`, `math`, `cmath`,
`_statistics`, `binascii`, `unicodedata`, `fcntl`, `grp`, `mmap`, `_posixsubprocess`, `resource`, `select`, `termios`, `_socket`, `_md5`,
`_sha1`, `_sha2`, `_sha3`, `_blake2`, `zlib` and `_testinternalcapi`. Its threads get 4 MiB stacks.

**git** works on your own folders: `init`, `add`, `commit`, `diff`, `branch`, `checkout`, `status`, `log` and the rest. `/etc/gitconfig`
makes the Editor app git's editor and `more` its pager. It has no https or ssh remotes.

## Building them

The ports are steps of DeviOS's own build file: `build.dv` ends with `-include ports/ports.dv`. So they are built by DeviOS, with `dvmake`
or `devios-rebuild` ([selfbuild.md](selfbuild.md)), not by `make` on the PC.

1. **The sources.** `ports/sources.txt` pins every tarball: `FILE SHA256 BYTES URL`. The tarballs are not in the repository. On a PC,
   `ports/fetch.sh` downloads them into `ports/dl/` and checks each SHA-256. Put that folder into the source tree DeviOS builds from.
2. **The build.** In DeviOS:

   ```bash
   devios-rebuild                       # the whole system, the ports included
   dvmake -C /usr/src --only python     # only this step; the steps before it must have run once
   ```

   The steps are `musl`, `musl-check`, `zlib`, `python`, `python-check`, `git`, `git-check`, `bash` and `bash-check`. Each `-check` step
   runs what was just built, inside DeviOS: a C program against musl (printf with floats, `strtod`, `sqrt`, `malloc`, `qsort`, `errno`,
   `setenv`, `time`, stdio files); a Python script (zlib, `re`, `json`, `hashlib`, `struct`, `itertools`, `collections`, f-strings); git's
   `init`, `add`, `commit`, `diff`, `branch`, `checkout`, `status` and `log` in a new repository; the new bash running a script of pipes, redirections, subshells, functions and arrays.
3. **What is missing is skipped.** dvtar checks each tarball's SHA-256 before it unpacks anything ([ports-dvtar.md](ports-dvtar.md)). A
   port whose tarball is not there is skipped with a message, and its package is left out (`optional = 1`), so a tree without the tarballs
   builds the rest of DeviOS exactly as before.
4. **Finished ports are kept.** A port step whose lines have not changed since its last good run takes its outputs from
   `selfbuild/pkgcache/` in the source tree instead of compiling again. Delete that folder to build the ports anew.

`ports/ports.dv` sets what all ports share: `PORTS_DL` (where the tarballs are, `ports/dl`), `PORT_CC`, `PORT_LD`, `PORT_AR` and
`PORT_DVTAR` (DeviOS's tools), `PORT_OPT` (`-O0` by default) and `PORT_CFLAGS` (with `-mlong-double-64`). Everything is staged in
`build/ports/root`, and the packages take their files from there.

## How each port is made

There is no `configure` in these builds and no shell runs them: dvmake starts the compiler directly. What a port's own build system would have found out
is written down once, in the port's folder.

- **musl** (`ports/musl/`): `gen-dv.py` turns musl's Makefile into `musl-lists.dv`, the x86-64 versions of files chosen over the generic
  ones. `mkhdrs.c`, compiled and run in the build, makes `bits/alltypes.h`, `bits/syscall.h` and `version.h` as musl's sed scripts do.
  `overlay/` has a `float.h` for `long double` = `double`. musl's x86-64 math files (x87 assembly) and `src/complex` are left out; the
  generic C versions are used. Thread-local storage is local-exec.
- **zlib**: its 15 library files go into `libz.a`.
- **Python** (`ports/python/`): `pyconfig.h` is what Python's configure writes for x86-64 musl, edited by hand where DeviOS's compiler
  differs; every edit is marked "DeviOS": no computed gotos, no x87 or x64 inline asm, gcc's `__atomic` builtins instead of
  `<stdatomic.h>`, no SIMD parts of the HACL hashes, no `dlopen`, no perf trampoline, no uuid, `SIZEOF_LONG_DOUBLE` 8. `gen-dv.py` makes the
  file lists, `config.c` (the table of built-in modules) and `_sysconfigdata`. `_freeze_module` is built and run in DeviOS to freeze
  importlib and the other frozen modules. `-z stack-size=0x400000` gives threads their 4 MiB.
- **git** (`ports/git/`): `gen-dv.py` takes git's Makefile without OpenSSL, curl, expat, gettext, Tcl/Tk, Perl, Python, Rust and Unix
  sockets, and with git's own regex. `devios-config.h` holds the values with spaces in them, because dvmake passes words without shell
  quoting. `genhdrs.py` writes `command-list.h`, `config-list.h` and `hook-list.h`, run by the Python just built; that is why git comes after
  Python and needs Python's tarball too.
- **bash** (`ports/bash/`): `config.h` and `buildconf.h` stand in for configure (`mkconfig.py` makes them from bash's `config.h.in` and
  `config.table`); bash's generators are compiled and run in the build; the official patches are applied by `dvpatch.c`, also compiled in the
  build.

Making these build found gaps in the toolchain, and they were closed in the compiler, not worked around in the ports: floating point, the
AT&T assembler for musl's `.s` files, `alias` and `visibility`, thread-local storage, VLAs and `alloca`, wide strings, initialized flexible
array members, `va_arg` of structs, linking with archives, `ar`, and `cc` linking programs itself. The details are in
[ports-compiler.md](ports-compiler.md), [ports-linker.md](ports-linker.md) and [ports-dvtar.md](ports-dvtar.md).

## Porting something else

1. Add the tarball to `ports/sources.txt` with its SHA-256, size and address.
2. Write `ports/NAME/NAME.dv`: unpack with `dvtar -x --sha256`, compile each file with `$(PORT_CC) $(PORT_CFLAGS)`, archive or link,
   copy the results into `build/ports/root`, and mark them as outputs. Look at `ports/zlib/zlib.dv` first, it is the smallest. Guard the steps
   so they are skipped when the tarball is missing.
3. Include it from `ports/ports.dv`.
4. A package file in `pkg/` with `optional = 1` ships it ([packages.md](packages.md)).

When the compiler refuses something, it says where. Fix the compiler if you can; the rule is that ported code is compiled unchanged.

## Not built

- In Python: `_ssl` and `_hashlib` (no OpenSSL), `_ctypes` (no libffi), `_sqlite3`, `_bz2`, `_lzma`, `_uuid`, `readline`, `_curses`, `_dbm`,
  `_gdbm`, `_tkinter`, `pyexpat` and `_elementtree`. Their libraries were not ported. There is no `pip` with https.
- In git: network remotes (no curl, no sockets), translations, the Perl and Python commands.
- No shared libraries anywhere: every program is static, and `python3` cannot load extension modules.
