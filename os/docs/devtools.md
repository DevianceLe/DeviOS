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
| `devtools` | `cc` (C and C++), `as`, `ld`, their headers, `/hello.c` | DeviOS's own compiler ([compiler.md](compiler.md), [cxx.md](cxx.md)) |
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
([unix-tools.md](unix-tools.md)). Some programs cannot run yet on DeviOS's Linux layer, among them `htop`, `tmux`, `strace` and `gdb`
([unix-tools.md](unix-tools.md), "What does not run yet").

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

```sh
pkg install musl-dev         # once: the C library for linking
cc -O2 -o hello /hello.c
./hello
```

`cc` makes static programs for 64-bit Linux, which DeviOS runs on its Linux layer. C++ works with `c++` where the C++ runtime is installed. What C
the compiler takes is in [c-dialect.md](c-dialect.md); how DeviOS builds itself, and how to rebuild one part, is in [selfbuild.md](selfbuild.md).

## Processors without AVX

DeviOS's own tools are plain x86-64: `git`, `python3`, `bash`, `cc`, `as`, `ld` and `dvmake` contain no AVX instruction. Alpine builds its packages
for plain x86-64 too.
