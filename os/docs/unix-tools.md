# Unix tools

DeviOS has its own Terminal commands, written for it, and adds the everyday Unix tools it lacks from Alpine's catalog: tar, gzip, xz, awk, less, ssh,
rsync, strings and many more. This document lists which command comes from where, how they live side by side, and which tools cannot run yet and
why.

## What you get

The package `pkg-unix-tools` is a default package, so a computer gets it with its next update. It has no files of its own: it brings Alpine
packages, which Software's worker fetches from the catalog ([packages-alpine.md](packages-alpine.md)). DeviOS's own commands stay the ones on PATH,
so nothing that worked before changes.

| Package | Alpine packages it brings |
|---|---|
| `pkg-unix-tools` | tar gzip xz zstd bzip2 unzip zip gawk patch less file jq bc diffutils, and the two packages below |
| `pkg-unix-tools-sys` | coreutils findutils procps-ng util-linux-misc psmisc flock tree pciutils dmidecode iasl lscpu binutils |
| `pkg-unix-tools-net` | netcat-openbsd traceroute bind-tools rsync openssh-client-default curl |

There are three packages because the installed system reads at most 16 `depends` of one package ([packages.md](packages.md)).

On a computer that has no Alpine programs yet, that is up to about 90 packages: roughly 21 MB to download and 65 MB on the drive. The biggest parts
are `file`'s magic database and binutils, about 11 MB each. Removing `pkg-unix-tools` leaves the tools in place; `apk del NAME...` removes them.

### Added from Alpine

- **Archives:** `tar` (GNU; `-z`, `-J`, `-j`, `--zstd` through the programs below), `gzip`, `gunzip`, `zcat`, `xz`, `zstd`, `bzip2`, `unzip`, `zip`.
- **Text:** `awk` (gawk), `patch`, `less`, `file`, `jq`, `bc`, `diff3`, `sdiff`.
- **Files and processes:** from coreutils `timeout`, `nohup`, `tac`, `shuf`, `split`, `join`, `nproc`, `install`, `mktemp`, `truncate`, `md5sum`,
  `sha1sum`, `sha512sum`, `chown`, `dd` and the rest; from util-linux `setsid`, `column`, `taskset`, `nsenter`, `flock`; from procps `pgrep`,
  `pkill`, `pidof`, `watch`, `w`; from psmisc `killall`, `pstree`, `fuser`; `tree`.
- **Hardware:** `dmidecode` (reads `/sys/firmware/dmi`), `iasl` (`iasl -d` on a copy of a table from `/sys/firmware/acpi/tables/`), `lscpu`.
- **Network:** `nc`, `traceroute` (use `-I`, see below), `dig`, `rsync`, `ssh`, `scp`, `sftp`.
- **Programs:** `strings`, `objdump`, `readelf`, `nm`, `size` (binutils).

## DeviOS's own commands

| Made in | Package | Commands (examples) | `/usr/bin/NAME` is |
|---|---|---|---|
| [`user/term/`](../user/term/) (dvsh) | `app-terminal` | ls cat cp mv rm find grep sed tr sort diff od hexdump xxd xargs more man ... | a two-line script `#!/usr/bin/dvsh -A`: dvsh runs the command of that name |
| [`user/sys/`](../user/sys/) (dvsys) | `pkg-sys` | lspci lsusb lsblk blkid sensors swapon swapoff modload modlist storage machine-color ... | a script `#!/usr/bin/dvsys` |
| [`user/net/`](../user/net/) (dvnet) | `net-tools` | ip ifconfig ss netstat ping host nslookup ntpdate vpn | a script `#!/usr/bin/dvnet` |
| [`user/software/`](../user/software/) (dv-software) | `app-software` | curl wget apk pkg devios-update | a script that runs dv-software |

The lists are in [`mk/term.mk`](../mk/term.mk) (`TERM_CMDS`), [`mk/sys.mk`](../mk/sys.mk) (`SYS_CMDS`) and [`mk/net.mk`](../mk/net.mk)
(`NET_CMDS`). A new dvsys command needs its `main` in `user/sys/<area>.c`, a line in `user/sys/cmds.h` and its name in `SYS_CMDS`.

In the Terminal PATH is `/bin:/usr/bin` (`/etc/profile`), and `/bin` is a link to `/usr/bin`; boot jobs get `/usr/bin:/bin:/usr/sbin:/sbin`. `which NAME` tells which file runs; `help` lists every command;
`man NAME` explains one.

## Ours and Alpine's side by side

Where Alpine has a command that DeviOS has too (at that path, or by that name in `/usr/bin` or `/usr/sbin`), Alpine's goes to
`/usr/alpine/bin/NAME` instead of being left out ([`lib/pkg/apk_put.c`](../lib/pkg/apk_put.c)). That folder is not on PATH. The install says how
many such commands a package has, and the log names each one:

```
apk: DeviOS's /usr/bin/od stays; coreutils 9.11-r3's is /usr/alpine/bin/od
```

If DeviOS ever drops one of its commands, the next change of that Alpine package puts Alpine's at the real path. A link moved into the side folder is
made absolute. To have GNU's commands first in one shell:

```sh
PATH=/usr/alpine/bin:$PATH
```

What lands there:

- coreutils' `ls`, `cat`, `cp`, `date`, `sort` and about 45 more; findutils' `find` and `xargs` (GNU `find` has `-mtime`, `-path`, `-prune`,
  `-printf`); diffutils' `diff` and `cmp` (GNU `diff -r`); procps' `ps`, `free`, `uptime`; util-linux's `more`, `rev`, `swapon`, `swapoff`;
  bind-tools' `host` and `nslookup`; binutils' `ar`, `as` and `ld` (DeviOS's own toolchain stays first).
- `lspci`: DeviOS's (`-n`, `-nn`, `-v`) stays; Alpine's `/usr/alpine/bin/lspci -s 03:00.0 -vv`, `-t` and `-x` read
  `/sys/bus/pci/devices/*/` as Linux lays it out (`vendor`, `device`, `class`, `revision`, `subsystem_vendor`, `subsystem_device`, `irq`,
  `resource`). That folder comes from the add-on of the package `mod-hwfacts`.
- `curl`: DeviOS's stays (fetching only: `-s -S -I -L -k -f -v -o`). Alpine's `/usr/alpine/bin/curl` has `-m`, `-w`, `-d`, `-H`, `-X` and the rest,
  but see the name lookup problem below.
- `od`: GNU's is `/usr/alpine/bin/od`, and DeviOS's learnt GNU's options (below).

### DeviOS's `od` with GNU's options

When one of GNU's options is given, dvsh's `od` takes them all: `-t a|c|d|o|u|x[1|2|4|8|C|S|I|L][z]` (several), `-A d|o|x|n`, `-j SKIP`,
`-N COUNT`, `-w[N]`, `-v`, the long forms `--format=`, `--address-radix=`, `--skip-bytes=`, `--read-bytes=`, `--width`, `--output-duplicates`, and
the old letters `-b -c -d -o -s -i -l -x` among them. Its output then is GNU od's, byte for byte; repeated lines fold into `*` unless `-v`. Without
those options `od`, `od -c`, `-x`, `-o` and `-b` behave as before.

## What does not run yet

These tools are not in the packages because they cannot work on DeviOS's Linux layer yet:

| Tool | What happens | What DeviOS lacks |
|---|---|---|
| `top`, `vmstat`, `htop` | "library failed cpu statistics", "No btime in /proc/stat" | `/proc/stat`'s `btime`, `ctxt`, `processes`, `procs_running` lines, `/proc/loadavg`, `/proc/vmstat` |
| `sysctl` | no `/proc/sys` | a full `/proc/sys` (only a few files are there) |
| `lsof` | shows only the program file | `/proc/PID/fd`, `cwd` and `root` of other programs |
| `tcpdump` | no capture | packet sockets (`AF_PACKET`) |
| `ethtool` | "Cannot get device settings" | `SIOCETHTOOL` |
| `strace`, `gdb` | `PTRACE_TRACEME: Function not implemented` | `ptrace` |
| `tmux`, `screen`, `script` | "fork failed: Invalid argument" | pseudo-terminals for Linux programs (`forkpty`) |
| `lsusb` from usbutils | "unable to initialize libusb: -99" | `/sys/bus/usb` or `/dev/bus/usb` (DeviOS's own `lsusb` works) |
| `chrt` | `sched_getscheduler: Function not implemented` | the scheduler policy calls |

Partly working:

- `traceroute` without `-I` prints only `*`, because ICMP errors do not come back to a UDP socket. `traceroute -I` works.
- **Alpine's `curl` cannot look names up:** it uses c-ares, which ends with "Could not contact DNS servers". An address, or
  `--resolve host:port:IP`, works. Programs that use musl's own resolver (`nc`, `ssh`, `rsync`) find names.
- `pgrep -a` shows `[name]`, without the command line.
- `watch` needs a terminal.

## Processors without AVX

DeviOS's own programs, the compiler's output included, are plain x86-64 and use no AVX. Alpine builds its packages for plain x86-64 as well.
