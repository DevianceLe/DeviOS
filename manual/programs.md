# Writing programs

- [What a program is](#what-a-program-is)
- [A first command](#a-first-command)
- [A first window](#a-first-window)
- [Adding files without changing the source](#adding-files-without-changing-the-source)
- [The libraries](#the-libraries)
- [System calls](#system-calls)
- [Devices](#devices)
- [/proc and /sys](#proc-and-sys)
- [Finding mistakes](#finding-mistakes)
- [Compiling on DeviOS](#compiling-on-devios)

The examples build programs for the web version, on Linux. The full system builds them the same way from [`os/`](../os/README.md), and
it can also compile programs on DeviOS itself: [Compiling on DeviOS](#compiling-on-devios).

## What a program is

A program is a static 64-bit ELF file. It uses the system calls of Linux on x86-64: the number in `rax`, the arguments in `rdi`, `rsi`,
`rdx`, `r10`, `r8`, `r9`, then `syscall`. Errors come back as negative numbers.

**Only whole numbers.** The emulated processor has no floating point and no SSE. A program must be compiled with
`-mgeneral-regs-only`, or it stops at its first such instruction. That is why ordinary Linux programs don't run in the browser. The
[Makefile](../system/Makefile) sets this for you. On a real PC programs may use `float` and `double`; only the kernel may not.

There is no standard C library in this repository. You have the choice between:

- the DeviOS libraries below, which all programs here use
- the small runtime in [compiler/runtime.c](../system/compiler/runtime.c) with [rt.h](../system/compiler/rt.h), which
  [bootcheck.c](../system/user/bootcheck/bootcheck.c) uses

The full system also has musl, the C library of Alpine Linux, built by DeviOS itself (`pkg install musl-dev`), so ordinary C programs
compile there ([below](#compiling-on-devios)).

A script works too: start it with `#!/bin/sh` and make it executable with `chmod +x`.

## A first command

**1.** Save this as `system/user/hello/hello.c`:

```c
#include "dvsys.h"
#include "klib.h"

int main(int argc, char **argv)
{
    char b[128];
    int n = ksnprintf(b, sizeof b, "Hello, %s! I am process %d.\n",
                      argc > 1 ? argv[1] : "world", dv_getpid());
    dv_write(1, b, (size_t)n);
    return 0;
}
```

**2.** In [system/Makefile](../system/Makefile), add this line under `# your own programs:`

```make
$(eval $(call program,hello,$(INC),user/hello/hello kernel/klib $(SYS)))
```

The three parts are the name, the compiler options, and the source files without `.c`.

**3.** In [system/mkimg.py](../system/mkimg.py), add `hello` to the end of the list `APPS`. That puts it into `/usr/bin`.

**4.** Build and start:

```bash
make -C system -j8 page
python3 emulator/serve.py docs
```

**5.** Open http://127.0.0.1:8020/ and type `hello there` in Terminal:

```
Hello, there! I am process 15.
```

## A first window

`system/user/hello/clicks.c`:

```c
#include "ui.h"
#include "klib.h"

#define CMD_ADD 1
static ui_widget *label;
static int count;

static int on_event(const struct ui_event *ev)
{
    if (ev->type != UI_EV_COMMAND || ev->command.id != CMD_ADD) return 0;
    char b[32];
    ksnprintf(b, sizeof b, "Clicks: %d", ++count);
    ui_widget_set_text(label, b);
    return 1;
}

int main(int argc, char **argv)
{
    if (ui_init(argc, argv, "clicks")) return 1;
    struct ui_window_desc d = {
        .title = "Clicks", .x = UI_POS_CENTER, .y = UI_POS_CENTER, .w = 260, .h = 120,
        .icon = UI_ICON_PROGRAM, .on_event = on_event,
    };
    ui_window *w = ui_window_open(&d);
    if (!w) return 1;
    label = ui_label(w, 20, 20, 220, 28, "Clicks: 0", UI_ALIGN_LEFT);
    ui_button(w, 20, 60, 120, 36, "Click me", CMD_ADD);
    return ui_run();
}
```

In the Makefile:

```make
$(eval $(call program,clicks,-DUI_CLIP_SHARED $(WL),user/hello/clicks $(DRAW) $(WIN) $(SYS)))
```

`$(DRAW)` is the drawing code and the widgets, `$(WIN)` the window and Wayland part, `$(SYS)` the system calls.

To show it in the start menu, save this as `system/data/usr/share/applications/clicks.desktop`:

```ini
[Desktop Entry]
Type=Application
Name=Clicks
Comment=Counts clicks
Exec=/usr/bin/clicks
Categories=Accessories;
X-DeviOS-Instance=single
X-DeviOS-Restore=none
```

In `mkimg.py`, add `clicks` to `APPS`, and to the list of names that starts with `about browser`. Build again. You find Clicks in the start
menu, or start it with `app launch clicks`. The id in `ui_init` must be the name of the `.desktop` file.

[kernel/apps.c](../system/user/about/apps.c) (About DeviOS) is a larger example. [desktop.md](desktop.md#ui-toolkit) describes the toolkit.

## Adding files without changing the source

`mkimg.py` takes a second folder. Its files are put on top of the disk:

```bash
mkdir -p /tmp/extra/usr/bin
cp my-program /tmp/extra/usr/bin/
cd system
python3 mkimg.py build/image /tmp/extra
python3 ../emulator/pack.py build/image ../docs/index.html
```

Doom is added in this way. For a page that loads extra files separately, see [the add-on format](emulator.md#the-add-on-format).

## The libraries

| Library | Header | Source | Content |
|---|---|---|---|
| libdvsys | [dvsys.h](../system/user/include/dvsys.h) | [user/libdvsys/](../system/user/libdvsys/) | System calls, memory, threads |
| libdvwl | [dvwl.h](../system/user/include/dvwl.h) | [user/libdvwl/](../system/user/libdvwl/) | The Wayland protocol |
| libdvui | [ui.h](../system/kernel/ui.h) | [user/libdvui/](../system/user/libdvui/), `kernel/ui_*.c` | Windows, widgets, menus, dialogs |

They are not separate files. Their sources are compiled into each program.

### libdvsys

It has two halves. The first are thin calls whose names start with `dv_`:

| Group | Functions |
|---|---|
| Files | `dv_open`, `dv_read`, `dv_write`, `dv_close`, `dv_fcntl`, `dv_pipe2`, `dv_ftruncate`, `dv_unlink`, `dv_rename`, `dv_mkdir` |
| Memory | `dv_mmap`, `dv_munmap`, `dv_shm_create` |
| Process | `dv_getpid`, `dv_gettid`, `dv_kill`, `dv_exit_group`, `dv_exit_thread`, `dv_getenv` |
| Time | `dv_mono_ns`, `dv_sleep_ms` |
| Waiting, sockets | `dv_poll`, `dv_socket`, `dv_connect`, `dv_sendmsg`, `dv_recvmsg` |
| Threads | `dv_thread_spawn`, `dv_futex_wait`, `dv_futex_wake`, `dv_mutex_lock`, `dv_mutex_unlock`, `dv_ncpus` |
| Anything else | `dv_syscall(number, a, b, c, d, e, f)` |

The second half gives programs some functions with the names they have inside the kernel, so the same source works in both places:
`kmalloc`, `kmfree`, `ksnprintf`, `strlcpy` ([klib.h](../system/kernel/klib.h)), `klog` ([debug.h](../system/kernel/debug.h)), `clock_ms`
([clock.h](../system/kernel/clock.h)), and `vfs_read_all`, `vfs_write_all`, `vfs_stat` ([vfs.h](../system/kernel/vfs.h)).

### libdvwl

A small Wayland client for programs that draw everything themselves. The main calls are `dvwl_connect`, `dvwl_send`,
`dvwl_set_dispatch`, `dvwl_flush`, `dvwl_read`, `dvwl_dispatch_pending` and `dvwl_roundtrip`.
[dv-doom.c](../doom/dv/dv-doom.c) uses it. `DVWL_DEBUG=1` in the environment prints the messages.

## System calls

These are all the calls that the kernel handles. Any other number returns `ENOSYS`, and the log gets one line about it. The tables come
from the `switch` statements in [linux.c](../system/kernel/addons/linux/linux.c), [linux_fs.c](../system/kernel/addons/linux/linux_fs.c),
[ux_event.c](../system/kernel/addons/linux/ux_event.c) and [ux_sock.c](../system/kernel/addons/linux/ux_sock.c).

"Accepted" means: returns success, does nothing.

### Files

| Call | Number | Notes |
|---|---|---|
| read, write, open, close | 0, 1, 2, 3 | |
| stat, fstat, lstat | 4, 5, 6 | |
| poll, ppoll | 7, 271 | |
| lseek | 8 | |
| ioctl | 16 | Terminals, `/dev/fb` and other devices |
| pread64, pwrite64 | 17, 18 | |
| readv, writev, preadv, pwritev, preadv2, pwritev2 | 19, 20, 295, 296, 327, 328 | |
| access, faccessat, faccessat2 | 21, 269, 439 | |
| pipe, pipe2 | 22, 293 | |
| select, pselect6 | 23, 270 | |
| dup, dup2, dup3 | 32, 33, 292 | |
| sendfile | 40 | |
| fcntl | 72 | |
| flock | 73 | Accepted |
| fsync, fdatasync, sync, syncfs | 74, 75, 162, 306 | |
| truncate, ftruncate | 76, 77 | |
| getcwd, chdir, fchdir | 79, 80, 81 | |
| rename, renameat, renameat2 | 82, 264, 316 | |
| mkdir, mkdirat, rmdir | 83, 258, 84 | |
| creat, openat | 85, 257 | |
| link, linkat | 86, 265 | Always `EPERM`: there are no hard links |
| unlink, unlinkat | 87, 263 | |
| symlink, symlinkat, readlink, readlinkat | 88, 266, 89, 267 | |
| chmod, fchmod, fchmodat | 90, 91, 268 | |
| chown, fchown, lchown, fchownat | 92, 93, 94, 260 | Accepted |
| utime, utimes | 132, 235 | Accepted |
| utimensat | 280 | |
| statfs, fstatfs | 137, 138 | |
| readahead, fadvise64 | 187, 221 | Hints for the file cache |
| setxattr to fremovexattr | 188 to 199 | Always `EOPNOTSUPP` |
| getdents64 | 217 | |
| newfstatat, statx | 262, 332 | |
| fallocate | 285 | Only for memory files |
| close_range | 436 | |

### Memory

| Call | Number | Notes |
|---|---|---|
| mmap, mprotect, munmap | 9, 10, 11 | |
| brk | 12 | |
| mremap | 25 | |
| msync, mincore | 26, 27 | |
| madvise | 28 | Only `MADV_DONTNEED` does something |
| mbind, set_mempolicy, get_mempolicy | 237, 238, 239 | There is one memory node |
| memfd_create | 319 | |
| membarrier | 324 | Query, and private expedited |

### Processes and threads

| Call | Number | Notes |
|---|---|---|
| clone, fork, vfork | 56, 57, 58 | |
| execve | 59 | |
| exit, exit_group | 60, 231 | |
| wait4, waitid | 61, 247 | |
| getpid, getppid, gettid | 39, 110, 186 | |
| set_tid_address, set_robust_list | 218, 273 | The second is accepted |
| arch_prctl | 158 | Thread pointers (FS, GS) |
| prctl | 157 | Name, parent-death signal, and a few that are only accepted |
| setpgid, getpgrp, getpgid, setsid, getsid | 109, 111, 121, 112, 124 | |
| umask | 95 | |
| futex | 202 | Wait, wake, requeue, wake-op, bitset, priority inheritance |
| kcmp | 312 | Only compares the caller's own files |
| dv_spawn | 1024 | DeviOS's own: starts a program in one step. Path, arguments, environment, three file numbers |

### Users

There is one user, with number 0 for programs.

| Call | Number | Notes |
|---|---|---|
| getuid, getgid, geteuid, getegid | 102, 104, 107, 108 | Always 0 |
| setuid, setgid, setreuid, setregid, setresuid, setresgid | 105, 106, 113, 114, 117, 119 | Accepted |
| getresuid, getresgid | 118, 120 | |
| getgroups | 115 | No groups |

### Scheduling

| Call | Number | Notes |
|---|---|---|
| sched_yield | 24 | |
| getpriority, setpriority | 140, 141 | The second is accepted |
| sched_setparam, sched_getparam | 142, 143 | Accepted; always 0 |
| sched_setscheduler, sched_getscheduler | 144, 145 | Real-time classes: `EPERM` |
| sched_get_priority_max, sched_get_priority_min | 146, 147 | |
| sched_setaffinity, sched_getaffinity | 203, 204 | The first is accepted |
| ioprio_set, ioprio_get | 251, 252 | |
| getcpu | 309 | Always processor 0 |

### Signals

| Call | Number | Notes |
|---|---|---|
| rt_sigaction, rt_sigprocmask, rt_sigreturn | 13, 14, 15 | |
| pause, rt_sigsuspend | 34, 130 | |
| kill, tkill, tgkill | 62, 200, 234 | |
| rt_sigpending | 127 | |
| sigaltstack | 131 | |

### Time and system

| Call | Number | Notes |
|---|---|---|
| nanosleep, clock_nanosleep | 35, 230 | |
| gettimeofday, settimeofday, time | 96, 164, 201 | |
| clock_settime, clock_gettime, clock_getres | 227, 228, 229 | Only the real-time clock can be set |
| times, getrusage | 100, 98 | |
| uname | 63 | Says `Linux`, release `6.6.0-devios`. The command `uname` says DeviOS |
| sysinfo | 99 | |
| getrlimit, setrlimit, prlimit64 | 97, 160, 302 | The second is accepted |
| reboot | 169 | |
| getrandom | 318 | |

### Events

| Call | Number | Notes |
|---|---|---|
| epoll_create, epoll_create1, epoll_ctl | 213, 291, 233 | |
| epoll_wait, epoll_pwait, epoll_pwait2 | 232, 281, 441 | |
| eventfd, eventfd2 | 284, 290 | |
| signalfd, signalfd4 | 282, 289 | |
| timerfd_create, timerfd_settime, timerfd_gettime | 283, 286, 287 | |
| inotify_init, inotify_init1, inotify_add_watch, inotify_rm_watch | 253, 294, 254, 255 | |

### Sockets

| Call | Number | Notes |
|---|---|---|
| socket, socketpair | 41, 53 | Unix (stream, seqpacket, datagram), IPv4 and IPv6 (TCP, UDP, ping). IPv6 only for this computer and IPv4 addresses in IPv6 form |
| connect, bind, listen, accept, accept4 | 42, 49, 50, 43, 288 | |
| sendto, recvfrom, sendmsg, recvmsg | 44, 45, 46, 47 | Unix sockets can pass open files |
| sendmmsg, recvmmsg | 307, 299 | |
| shutdown | 48 | |
| getsockname, getpeername | 51, 52 | |
| setsockopt, getsockopt | 54, 55 | |

### Known, but always ENOSYS

rseq (334), pidfd_open (434) and clone3 (435). C libraries then use the older way. Number 19536 belongs to
a test of live kernel patches.

## Devices

| File | Use |
|---|---|
| `/dev/null`, `/dev/zero` | As usual |
| `/dev/random`, `/dev/urandom` | Random numbers |
| `/dev/tty`, `/dev/ptmx`, `/dev/pts/N` | Terminals |
| `/dev/stdin`, `/dev/stdout`, `/dev/stderr`, `/dev/fd/N` | The program's own open files |
| `/dev/shm/NAME` | Named shared memory. The folder can't be listed |
| `/dev/ram0` | The disk |
| `/dev/kmsg` | Writes to the [log](kernel.md#the-log). `<N>` in front sets the level |
| `/dev/applog`, `/dev/wlapplog`, `/dev/dvulog` | Log output of apps and services |
| `/dev/fb` | The screen, for the compositor. The commands are in [devshell.h](../system/kernel/devshell.h) |
| `/dev/input` | Keyboard and mouse events, for the compositor |
| `/dev/wm` | Kernel and compositor |
| `/dev/shell` | Kernel and dv-shell |
| `/dev/dvsessctl`, `/dev/dvsession` | Kernel and dv-session |
| `/dev/netctl` | Kernel and dv-netd |
| `/dev/snd/dvhw`, `/dev/uchr`, `/dev/dvseat`, `/dev/dvpower`, `/dev/dvupdate` | For hardware and services that the web version doesn't have; on a real PC: sound, USB, the accounts' seat, power and the updater |

A program for the desktop needs none of these. It talks to the compositor through the socket `/run/user/1000/wayland-0`.

## /proc and /sys

| File | Content |
|---|---|
| `/proc/PID/...`, `/proc/self/...` | `stat`, `status`, `statm`, `comm`, `smaps_rollup`, `exe`, `task/`. For the program itself also `maps` and `mounts`. `ls /proc` doesn't list the numbers |
| `/proc/procs` | All processes, one per line. `ps` reads it |
| `/proc/cpuinfo`, `/proc/stat`, `/proc/cpustat` | Processor |
| `/proc/meminfo`, `/proc/swaps` | Memory |
| `/proc/uptime`, `/proc/version`, `/proc/cmdline` | Start time, version, kernel options |
| `/proc/mounts` | File systems |
| `/proc/modules`, `/proc/modset` | Kernel modules |
| `/proc/net/dev`, `route`, `tcp`, `udp` | Network |
| `/proc/kmsg` | The log as `LEVEL MILLISECONDS TEXT` |
| `/proc/devctl` | System settings. Can be written, see below |
| `/proc/dvsys`, `/proc/dvlinux` | What each thread waits for; about the system call layer |
| `/proc/powerplan`, `/proc/recovery`, `/proc/netonce` | Power plan, kind of start, one-time network start |
| `/sys/devices/system/cpu/` | Which processors there are |

`/etc/resolv.conf` is also made by the kernel. It names the DNS server from DHCP.

**/proc/devctl.** Reading shows settings, one per line. Writing one line changes one:

```sh
echo "tz Europe/Berlin" > /proc/devctl
echo "hour12 0" > /proc/devctl
echo "open /etc/motd" > /proc/devctl
```

The words are `backlight N`, `tz ZONE`, `hour12 0|1`, `layout us`, `repeat DELAY RATE`, `sensors 0|1`, `stats 0|1`, `time SECONDS`,
`loglevel N`, `dmesg-clear`, `modload NAME`, `mount SOURCE DIR TYPE ro|rw`, `umount DIR`, `sync`, `launch ID [ARG]` and `open PATH`.

## Finding mistakes

- `dmesg | tail` shows why a program was ended, and which system calls it wanted that don't exist.
- An app's output goes to the log, in lines that start with `app NAME:`.
- Start an app from Terminal to see its output there: `/usr/bin/clicks`.
- `memstat` shows how much memory each program uses.
- With `?log` in the page's address, `devios.log` in the browser's console has the whole log.
- On a real PC a program that crashes ends with status 139 (bad memory access) or 132 (an instruction DeviOS does not take), and the
  kernel goes on.

## Compiling on DeviOS

On a real PC you don't need Linux to write a program: DeviOS has its own C and C++ compiler, assembler and linker, and builds itself
with them.

**The easy way** is `dv-build`. It takes one file or a folder, finds out what it is (a Makefile, CMake, Meson, configure, Cargo, Go,
npm, Python, or just `.c` and `.cpp` files), builds into `./build`, prints the first errors short, and names the command that installs a
missing tool. `--run` runs the result, `--install-tools` installs what is missing first.

```sh
dv-build hello.c --run -- one two      # compile, run with two arguments
dv-build ~/src/project --release       # a folder
```

Exit status: 0, the build's own when it failed, 2 when there was nothing to build, 127 when a tool is missing.
[compile-on-devios.md](../os/docs/compile-on-devios.md) has all of it.

**By hand:** `cc` and `c++` are DeviOS's own compiler (package `devtools`; `pkg install musl-dev` once for linking). They take gcc's usual
flags (`-O2 -g -Wall -std=c11 -pthread -MMD -I -D -l -L` and more) and ordinary Makefiles (`make CC=cc`). Programs are static; there are no
shared libraries (`-shared`) and no `_Complex` yet. `long double` is 8 bytes, as DeviOS's C library has it; `<stdatomic.h>` and `_Generic`
work ([devtools.md](../os/docs/devtools.md#compiling-your-own-program), [c-dialect.md](../os/docs/c-dialect.md)).

```sh
cc -O2 -Wall -o hello hello.c -lm
make CC=cc
```

**The GNU toolchain:** `pkg install dev-gnu` brings Alpine's gcc and g++, make, cmake, ninja, meson, the autotools, pkg-config and pip, set up
to work beside DeviOS's own compiler. A new Terminal then has `CC=gcc` and `CXX=g++`. Use it for cmake, meson and autotools projects, C++
projects and anything that needs shared libraries. `dv-gnu make` is for Makefiles that call `cc`, `as` or `ld` by name.

**Things to know:**

- DeviOS has no named pipes, so GNU make's `-j` warns about its jobserver: use `make -j8 --jobserver-style=pipe` (`dv-build` does).
- `/bin/sh` is bash only when the package `base-shell` is installed; DeviOS's own small shell cannot run configure scripts. Run them with
  `bash ./configure`.
- Every program must run on processors without AVX: never `-march=native`, `-mavx` or x86-64-v2/v3 builds.
- Other languages come from Alpine's catalog: `apk add go`, `apk add cargo`, `apk add nodejs npm`.

**A program with a window:** the kit that DeviBuilder uses works by hand too: `appkit new NAME`, `appkit build`, `appkit run`
([appkit.md](../os/docs/appkit.md), and the kit's guide [`os/apps/appkit/guide.md`](../os/apps/appkit/guide.md)). Programs built for Linux,
from Alpine or elsewhere, run on DeviOS's Linux layer as they are ([linux-programs.md](../os/docs/linux-programs.md)).

**Notifications** from your program: connect to the socket `/run/dv-notify.sock` and send a `show` record, as `dv-notify` does
([`dvnotify.h`](../os/user/include/dvnotify.h)), or just run `dv-notify TITLE BODY`.
