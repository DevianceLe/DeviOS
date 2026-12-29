# Compiling something on DeviOS: dv-build

To compile a program of your own on a DeviOS computer there is one command, **`dv-build`** (package `devtools`, installed by default). It
finds out what kind of project it is given, takes the compilers that work here, builds, and says in a few lines what happened. DeviBuilder's
action **compile** runs the same command. Read this if you want to build a C, C++, Go, Rust, Python or Node project on DeviOS.

## In Terminal

```
dv-build [PATH] [--run] [--release|--debug] [--install-tools] [-v] [-- ARGS FOR THE PROGRAM]
```

| You give it | It does |
|---|---|
| nothing, or a folder | looks for the first of: `Makefile` (make -jN), `CMakeLists.txt` (cmake into `build/`, with ninja when there is one), `meson.build` (meson setup and compile in `build/`), `configure` (`bash ./configure`, then make) or `configure.ac` (`autoreconf -fi` first), `Cargo.toml` (cargo build), `go.mod` (go build into `build/`), `package.json` (npm install when its packages are missing, `npm run build` when it has that script), `pyproject.toml`, `setup.py` or `main.py` (`python3 -m compileall`). A folder with none of them but `.c` or `.cpp` files: they are compiled together into `build/<folder>` |
| one `.c`, `.cpp`, `.cc` or `.cxx` file | compiles it into `build/<name>` beside it |
| one `.py` or `.js` file | checks that it compiles (`python3 -m py_compile`, `node --check`); with `--run` runs it |
| one `.go` or `.rs` file | `go build` or `rustc` into `build/<name>` |
| `--run` | runs what it built (`-- ARGS` go to the program), in the folder you are in. A project that made several programs: it lists them and runs none, unless one is named like the folder |
| `--release`, `--debug` | `-O2` or `-O0 -g` for one file; CMake's `Release` or `Debug`; Meson's `release` or `debug`; cargo with or without `--release`; `CFLAGS` for configure |
| `--install-tools` | installs a missing tool with the command it names (below), then goes on |
| `-v` | shows the tools' output as it comes (a terminal shows it anyway; DeviBuilder gets only the short report) |

What it says, one line each, starting with `dv-build:`: what it found, which tools it took, "Built ... in N ms", and with `--run` the
program's own output and its exit status. A failed build shows **the first errors** (up to 10 lines with `error:`, `undefined reference`,
`cannot find` and the like; without such lines the last 12 lines) and where the whole output is: `build/dv-build.log`, or `build/<name>.log`
for one file.

**Exit status:** 0 when it worked; the build tool's status when the build failed; with `--run` the program's; 2 for a wrong use or nothing to
build; 127 when a tool is missing.

## Which compiler

**C and C++:** gcc and g++ (Alpine's, from the package `dev-gnu`) when they can make a program here: dv-build compiles and runs a two-line test
with them each time (about a quarter of a second). Otherwise DeviOS's own `cc` and `c++` ([compiler.md](compiler.md), [cxx.md](cxx.md)); it
says so in one line. `$CC` and `$CXX` win when you set them. For make, CMake, Meson and configure it sets `CC` and `CXX` to the compilers that
work (a Makefile's own `CC =` still wins). `-lm` and `-lpthread` are added when a source includes `math.h` or `pthread.h`.

**A missing tool:** it names the one command that brings it, DeviOS's own package where there is one:

| Tool | Command |
|---|---|
| cc, c++ | `pkg install devtools` |
| the C library for cc (`/usr/lib/crt1.o`, `libc.a`, the headers) | `pkg install musl-dev` |
| bash (configure scripts need it: DeviOS's own shell cannot run them) | `pkg install base-shell` |
| python3 | `pkg install python3` |
| gcc, g++, make, cmake, meson, ninja, autoreconf | `pkg install dev-gnu` ([devtools.md](devtools.md)) |
| cargo, rustc, go | `apk add cargo`, `apk add rust`, `apk add go` |
| node, npm, pip3 | `apk add nodejs`, `apk add npm`, `apk add py3-pip` |

The list is `installs[]` in [`user/devbuild/devbuild.c`](../user/devbuild/devbuild.c).

**A trap it takes care of:** DeviOS has no named pipes (`mkfifo` says "Function not implemented"), and GNU make 4.4's `-j` makes one for its
jobserver (it warns, then goes on). dv-build gives make `MAKEFLAGS=--jobserver-style=pipe`; by hand: `make -j8 --jobserver-style=pipe`.

**What it does not do:** install a project (`make install`), fetch a project's own libraries (pip packages, a missing `-dev` library: the
compiler's error names the header, and `apk search` finds the package), or change a compiler. Everything runs as whoever started it, in the
folder it was given; nothing needs a right.

## In DeviBuilder: the action "compile"

Ask in plain words: "compile ~/src/hello.c and run it", "build the project in ~/src/foo". The model calls **compile** with the full path, with
`run` when you want to see it run, and with `how` (release or debug) when you said so. You get a card with dv-build's exact command; **Compile**
(or **Compile and run**) runs it in the file's folder, for 30 minutes at most. A folder, or `run`, makes the card red: a Makefile, a configure
script or the program itself runs with all your rights. The report (the steps, the first errors, the program's output) comes back into the
talk, and the model passes the errors on in plain words. When dv-build names a missing tool, the model asks for it with **install_program**,
a card of its own. In Full mode it runs without the card, like the other actions ([actions.md](actions.md)).

An app that DeviBuilder makes is still built with its own **build** action, by the kit behind the fence ([appkit.md](appkit.md)), not with
compile.

Where: `m_compile` in [`apps/actions/act_table.c`](../apps/actions/act_table.c); what the model is told about it is in
[`apps/builder/bld_about.c`](../apps/builder/bld_about.c).

## Not tried yet

A real CMake or Meson project was not built with dv-build: neither comes with DeviOS until you add `dev-gnu`.
