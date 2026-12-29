# Running Linux programs

DeviOS is not Linux. It has its own kernel, written from scratch, and none of Linux's code. But it understands Linux's way of talking to a
kernel, so programs built for 64-bit Linux run on it unchanged: GNU bash, git, Python, Firefox, Chrome, Jellyfin, the tools from Alpine's catalog.
The part that makes this work is the **Linux layer**, the add-on `linux.ko`. This guide says what runs, how to get programs, and what does not work
yet. The details are in the reference documents linked from each section.

## In short

| Works | Not yet |
|---|---|
| static and dynamic x86-64 programs (musl and glibc) | 32-bit Linux programs |
| processes, threads on every CPU, signals, shared memory | `ptrace` (no `strace`, no `gdb`) |
| files on ext4, XFS, FAT and NTFS; `/proc` and some of `/sys` | `exec` from a program with several threads |
| local sockets, TCP, UDP, ICMP, the routing part of netlink | IPv6 off the computer; packet sockets |
| Wayland programs (GTK, Qt, Firefox, Chrome, Electron apps) on DeviOS's desktop | X11 programs |
| ALSA sound | pseudo-terminals for Linux programs (`tmux`, `screen`) |
| installing from Alpine's catalog, live | Linux kernel modules, Linux drivers |

## How the Linux layer works

A Linux program asks the kernel for things with the `syscall` instruction and Linux's numbers: open this file, map this memory, start a thread.
DeviOS's kernel sends those requests to `linux.ko` ([`kernel/addons/linux/`](../kernel/addons/linux/)), which answers them the way Linux would,
using DeviOS's own file systems, memory manager, network stack and drivers underneath. `uname` says `Linux` with a release of `6.6.0-devios`, so
programs that check take the usual path.

| File | What it answers |
|---|---|
| `linux.c` | threads and their kernel halves, the system call table, processes (clone, execve, wait4, exit), signals, futexes, time, memory, `/proc` |
| `linux_fs.c` | the file calls, terminals, `/dev/fd` |
| `elf.c` | loading programs and their interpreter |
| `ux_event.c` | epoll, eventfd, timerfd, signalfd, a minimal inotify |
| `ux_memfd.c` | memfds and `/dev/shm` |
| `ux_sock.c`, `ux_netlink.c`, `net_linux.c` | sockets, netlink, interface ioctls, `/proc/net` |
| `ux_lane.c`, `ux_lane_poll.c` | calls that run on the program's own CPU without the kernel's lock |
| `ux_fence.c` | the fence for apps nobody has read ([fence.md](fence.md)) |
| `ux_pcm.c` | ALSA's shared pages, for sound |

`linux_mod.c` puts them together as one add-on. It is updated while programs run, and in the usual case they notice nothing
([linux-update.md](linux-update.md)). A system call the layer does not know answers `ENOSYS`, and the log says so once per call number:
`linux: pid N (name): system call NR not implemented`.

## Programs

### Static programs

A static x86-64 Linux program runs as it is: copy it over and start it. DeviOS's own compiler makes such programs ([devtools.md](devtools.md)), and so
does `gcc -static` on a Linux PC.

### Dynamic programs

A program that names an interpreter (`PT_INTERP`) gets it mapped beside it, high in the mmap area as Linux does, and starts there with the usual
auxiliary vector (`AT_PHDR`, `AT_BASE`, `AT_ENTRY`, `AT_RANDOM`, `AT_HWCAP`, `AT_SYSINFO_EHDR` ...). Every program also gets a vDSO, so `clock_gettime`
and `gettimeofday` cost no system call.

- **Alpine's programs** are built against musl and name `/lib/ld-musl-x86_64.so.1`. That loader comes from Alpine's own `musl` package, installed with
  the first Alpine program, so they get exactly the C library they were linked against ([packages-alpine.md](packages-alpine.md)).
- **Programs built for ordinary glibc Linux** (Chrome, Discord, Signal Desktop) use Debian's glibc and libraries from the package `lib-debian`
  (in `/usr/lib/x86_64-linux-gnu/`; the files are Debian's, listed by SHA-256, and never in this repository). `/etc/devios/loaders` has lines
  `FOLDER/ LOADER`: a program under FOLDER gets LOADER as its interpreter. Starting it that way, rather than as `ld.so PROGRAM`, keeps
  `/proc/self/exe` the program's own.

### Processes, threads and memory

Each program is a process with its own address space; the kernel is not mapped in it. Its threads run on every CPU. fork is copy-on-write; memory
can go to swap; a program that touches memory it may not ends with SIGSEGV and the system goes on; when memory and swap are full, a background program
is ended, never the one in front. Signals, futexes (also between processes, and `futex_waitv`), `alarm` and `setitimer` work as on Linux. A
program's image is mapped from the page cache when it starts from an ext4 root, not copied. Details: [processes.md](processes.md); how the
kernel uses every CPU, and what the Linux layer does for Wine and Proton: [smp-kernel.md](smp-kernel.md#wine-and-proton).

### Files, `/proc` and `/sys`

Linux programs see DeviOS's own file system tree: ext4, XFS, FAT and NTFS drives, and network shares ([netmount.md](netmount.md)). `/bin` is a link
to `/usr/bin`. A file unlinked while open stays readable until it is closed. Writable shared mappings of files go back to the file on `msync`
([processes.md](processes.md)).

What `/proc` has for them:

- `/proc/self/` and `/proc/<pid>/`: `stat`, `status`, `statm`, `comm`, `smaps_rollup`, `task/<tid>/`, `maps` (for oneself), `fd/` (one's own),
  `exe`;
- `/proc/cpuinfo`, `/proc/meminfo`, `/proc/mounts` (and `/etc/mtab`), `/proc/swaps`;
- `/proc/net/dev`, `route`, `tcp`, `udp`, `arp`;
- a few files of `/proc/sys` that programs ask for (inotify's limits, `fs/nr_open`, some network settings).

From `/sys`: the firmware's tables (`/sys/firmware/acpi/tables/`, `/sys/firmware/dmi`) and, with the add-on of `mod-hwfacts`, `/sys/bus/pci/devices/`
as Linux lays it out.

### Sockets and the network

Local sockets with fd passing and credentials, TCP and UDP over IPv4, ICMP sockets, and the routing part of netlink (interfaces, addresses, routes,
rules), with epoll, poll and select over all of them. Traffic to this computer stays in memory. Programs may have as many sockets as memory holds.
Details: [sockets.md](sockets.md); how network calls avoid the kernel's lock: [smp-net.md](smp-net.md).

### Programs with windows

DeviOS's desktop is a Wayland compositor, and Linux programs talk to it like to any Wayland compositor ([wayland.md](wayland.md)). GTK 3 and 4, Qt 6
and Chromium-based programs open their windows on DeviOS's desktop. The Terminal starts programs with `WAYLAND_DISPLAY` and `XDG_RUNTIME_DIR` set.
OpenGL comes from Mesa, in software or on supported graphics chips ([opengl.md](opengl.md)); Vulkan on NVIDIA cards is in [vulkan.md](vulkan.md).
There is no X server: X11-only programs do not run.

### Sound

ALSA programs play and record through DeviOS's sound service ([sound-control.md](sound-control.md), [sound-capture.md](sound-capture.md)).

### Apps nobody has read

Big programs that DeviOS's authors have not read, such as Chrome, Discord and Signal Desktop, run **behind the fence**: they reach only their own
folders and what they need, and they cannot change the system ([fence.md](fence.md)). The apps and how they are installed are in [apps.md](apps.md).

## Getting programs

- **Alpine's catalog:** Software > Programs, or `apk add NAME` in the Terminal. About 28,000 packages, checked against Alpine's signatures, installed
  live. DeviOS's own files always win over Alpine's. See [packages-alpine.md](packages-alpine.md).
- **The everyday Unix tools** (tar, gzip, less, awk, ssh, rsync, strings, dig ...) come from Alpine with the default package `pkg-unix-tools`. See
  [unix-tools.md](unix-tools.md).
- **bash** is the Terminal's shell, compiled by DeviOS itself. See [bash.md](bash.md).
- **Developer tools:** DeviOS's own C and C++ compiler, git, Python, and editors from Alpine. See [devtools.md](devtools.md).
- **Apps with a Start menu entry** (Firefox, Chrome, Signal, Discord, Jellyfin, a VPN app): their DeviOS packages are recipes that fetch the program
  from its official source when you install it. See [apps.md](apps.md) and [packages.md](packages.md).
- **Your own program:** copy a static binary over, or build it in DeviOS with `cc`.

## What does not work yet

| Missing | What it means |
|---|---|
| `ptrace` | no `strace`, `gdb`, `ltrace` |
| `execve` from a program with several threads | answers `ENOSYS`; most programs exec from a fresh fork and are not affected |
| pseudo-terminals for Linux programs | `tmux`, `screen`, `script` and other `forkpty` users fail (DeviOS's own Terminal has its own) |
| packet sockets (`AF_PACKET`), `SIOCETHTOOL` | no `tcpdump`, `ethtool` |
| IPv6 off the computer | IPv6 to other computers answers `ENETUNREACH`; `::1` works |
| `/proc/stat`'s `btime` and other lines, `/proc/loadavg`, `/proc/vmstat`, a full `/proc/sys` | `top`, `htop`, `vmstat`, `sysctl` fail |
| other programs' `/proc/<pid>/fd`, `cwd`, `root`, `cmdline` | `lsof` sees little; `pgrep -a` shows `[name]` |
| inotify events | inotify works but never reports a change, so file managers do not refresh by themselves |
| `clone3`, `pidfd_open`, `rseq` | answer `ENOSYS`; C libraries, GLib and Qt fall back |
| `timer_create`, `modify_ldt`'s writes, a Linux-like GDT | 32-bit Windows programs under Wine (WoW64) cannot run yet ([smp-kernel.md](smp-kernel.md#wine-and-proton)) |
| 32-bit (i386) Linux programs | not supported |
| X11 | no X server |
| Linux kernel modules | DeviOS's drivers are its own add-ons ([addons.md](addons.md)) |

The tools that fail because of these are listed in [unix-tools.md](unix-tools.md). If a program fails, look in the log for
`system call NR not implemented`: it names what the program asked for.
