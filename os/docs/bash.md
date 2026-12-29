# bash, the Terminal's shell

The Terminal runs GNU bash 5.3 (with its official patches up to 5.3.20), compiled by DeviOS's own compiler from the GNU sources. DeviOS's own
shell, `dvsh`, stays beside it for the Rescue Terminal and for when bash is missing. This document says what you get, how the Terminal picks its
shell, and how bash is built.

## What you get

- **The Terminal opens bash** as an interactive login shell, with a coloured prompt (`user@host:~$` in lilac and blue; a failed command's status
  shows in red before it), Tab completion of file and folder names, readline editing (arrows, Home/End, Ctrl+A/E/R, Ctrl+Left/Right), job control
  (Ctrl+Z, `bg`, `fg`, `jobs`, Ctrl+C), and `$COLUMNS`/`$LINES` that follow when you resize the window.
- **History** is written to `~/.bash_history` after every command (`history -a`), so it survives closing the window. Up to 5,000 lines are kept.
- **Every DeviOS command works from bash** under the same name, with the same output. `help` lists bash's own commands and then every command of the
  system; `help NAME` gives bash's help or the command's manual.
- **`/bin/bash` and `/bin/sh` are bash.** Without bash, `/bin/sh` is `dvsh`, so scripts keep running.
- **The Rescue Terminal** (Ctrl+Alt+Shift+T, title "Rescue Terminal") always runs `dvsh`, so a broken bash or a broken start file never locks you out.
- If bash cannot start, the Terminal says so in one line and gives you `dvsh` on the same window:
  `bash did not start (No such file or directory); this is the built-in shell. Type 'bash' to try again.`

bash comes in the package `base-shell` (default). It is not on the install media, so a drive installed from a medium starts with `dvsh` until you run
`pkg install base-shell` ([packages.md](packages.md)).

### Start files

| File | Read by | What it does |
|---|---|---|
| `/etc/profile` | every login shell (bash and dvsh) | `PATH=/bin:/usr/bin`, `HOME`, `USER`, `PAGER=more`, `EDITOR=edit`, `umask 022`, a few aliases (`ll`, `la`, `l`), then for bash `/etc/bash.bashrc` and `~/.bashrc` |
| `/etc/bash.bashrc` | every interactive bash | the history, the prompt, `help` |
| `~/.bashrc` | every interactive bash, after the one above | your own; made from `/etc/skel/dot.bashrc` the first time a Terminal opens |
| `~/.profile` | | made from `/etc/skel/dot.profile` the same way |
| `/etc/inputrc` | readline | key bindings |
| `/etc/termcap` | bash's own termcap code | the Terminal, as a subset of `xterm-256color` |
| `/etc/deviance/shell` | the Terminal | which shell it starts (below) |

Files in `/etc/skel` are named `dot.X` and copied to `~/.X` when that is missing.

## How the Terminal picks its shell

[`user/term/shells.c`](../user/term/shells.c), `shells_pick()`:

1. `term.shell=PATH` on the kernel command line (for tests);
2. else the first word of `/etc/deviance/shell` (written by `base-shell`; `/bin/bash`);
3. else `/bin/bash` when `/usr/bin/bash` is there;
4. else `/bin/dvsh`.

The shell starts as a login shell (`argv[0]` is `-bash`), session leader on the window's pseudo-terminal, with this environment: `TERM=xterm-256color`,
`COLORTERM=truecolor`, `HOME`, `USER` and `LOGNAME` of your account, `SHELL`, `PATH=/bin:/usr/bin`, `LANG=C.UTF-8`, and what Wayland programs need to
find the desktop.

When the shell cannot be started, or ends within 3 seconds with status 126 or 127 or by a signal, `/bin/dvsh` starts on the same window after one line
saying why. The Rescue Terminal never reads `/etc/deviance/shell`; it runs `dvsh` and falls back to bash. A Terminal that is open keeps its shell.

`/usr/bin/sh` is a small program of its own ([`user/sys/sh/`](../user/sys/sh/), package `pkg-sys`): bash when bash is installed, else `dvsh`.

The log says `term: shell <path> pid N`, `term: shell fallback (<reason>) pid N` or `term: rescue terminal pid N`.

## What the Terminal answers programs

Full-screen programs (vim, programs built on Ink, Bubble Tea or crossterm) ask the terminal about itself at start and wait for the answers.
[`user/term/term_vt.c`](../user/term/term_vt.c) answers:

| Query | Answer |
|---|---|
| DA1 `CSI c` | `CSI ? 62 ; 22 c` |
| DA2 `CSI > c` | the secondary attributes |
| DSR `CSI 5 n`, `CSI 6 n` | "ready", and the cursor position |
| OSC 10/11/12 `?` | the foreground, background and cursor colours as `rgb:RRRR/GGGG/BBBB`, ended the way the query was (BEL or ST) |
| XTVERSION `CSI > q` | `DCS > \| DeviOS Terminal ST` |
| DECRQM `CSI ? n $ p`, `CSI n $ p` | 1 set, 2 reset, 0 not known (synchronized output, mode 2026, is 0) |
| `CSI 18 t` | `CSI 8 ; rows ; cols t` |

Not answered: kitty's keyboard query `CSI ? u` (on purpose: the Terminal does not read kitty's key encoding), OSC 4 (the palette), `CSI 14 t` and
`CSI 16 t` (sizes in pixels). Programs end their queries with DA1, so a question without an answer costs nothing.

## How bash is built

Everything is in [`ports/bash/`](../ports/bash/):

| File | What it is |
|---|---|
| `sources.txt` | the download list: bash-5.3.tar.gz and the patches bash53-001 to 020 from ftp.gnu.org, with their SHA-256. Nothing of GNU's is in this repository |
| `dvpatch.c` | applies the 20 context diffs strictly, all or nothing, in DeviOS; `ctxpatch.py` is its twin for a PC and gives the same tree |
| `mkconfig.py`, `config.table`, `config.h` | bash's `configure` cannot run before the system has a POSIX shell, so `config.h` is written from bash's own `config.h.in` the way `config.status` does: from a real configure result for bash 5.3 on x86-64 Linux, then each change for musl and DeviOS's compiler with its reason (top of `config.table`) |
| `stdckdint.h` | stands in for `_Generic` and `__builtin_*_overflow`, which DeviOS's compiler lacks |
| `bash.dv`, `port.dv` | the build for dvmake: patch, config, the generators (mksyntax, mksignames, mkbuiltins, compiled and run in DeviOS), the C files, `ar`, then `ld` with musl's crt files and `libc.a` |

bash is built against musl (`x86_64-pc-linux-musl`) as part of the self-build ([selfbuild.md](selfbuild.md), [ports.md](ports.md)); it takes about
15 seconds and gives a static binary of about 2.6 MB. `SYS_BASHRC` is `/etc/bash.bashrc`; bash uses its own termcap code and its C `alloca`.
`/usr/bin/bash` comes only from DeviOS's own build.

## What the system does for bash

bash leans on a few Linux behaviours that DeviOS's Linux layer does as Linux does ([linux-programs.md](linux-programs.md)):

- **Job control and pipes:** fork, vfork, clone, execve, wait4, pipe2, dup2/dup3, setpgid, tcsetpgrp, sigaction, sigprocmask, sigsuspend, the
  terminal ioctls (`TCGETS`, `TCSETS`, `TIOCGWINSZ`, `TIOCSPGRP`) and `pselect6` with its signal mask (readline waits there).
- **`/dev/fd/N` and `/dev/stdin`:** opening one duplicates fd N at the time of the open, as on Linux. Process substitution (`<(cmd)`,
  `exec 3< <(cmd)`) depends on it.
- **A file unlinked while open stays readable until its last close.** bash writes a here-document to `/tmp`, opens it, unlinks it and reads it.
- **`#!` scripts** started by a Linux program get the name they were started by as their script argument, so `./script.sh` gets the right `$0`.

## Limits

- No locales: only `C.UTF-8`.
- No loadable builtins.
- Some of bash's own test suite differs because DeviOS's `od`, `awk`, `sed` and `cat` lack options the tests use, or because everything runs as root.
- Every program runs with root's rights, so `\u` in a prompt says `root`; the prompts use `$USER` instead.
