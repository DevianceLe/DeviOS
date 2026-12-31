# The fence: apps that nobody has read

Every program in DeviOS runs with full rights. The fence is the exception: a program behind it reads what a program needs, writes in its own
folders, draws its window, plays sound, and nothing else. [DeviBuilder](devibuilder.md) starts the apps it writes behind the fence, and the
compiler that builds them stands behind it too. Some large programs from known makers (Discord, Google Chrome, Signal) run behind a wider
form of it.

The fence is part of linux.ko, a swapped add-on ([small-core](small-core.md)): changing it needs no new core and no restart.

| What | Where |
|---|---|
| How to start a program behind it, what it may do, what is different for it | `user/include/fence.h` |
| The fence itself | `kernel/addons/linux/ux_fence.c`, included last by `linux_mod.c`; `ux_fence.h` before the others |
| One-line hooks | `linux.c`, `linux_fs.c`, `elf.c`, `ux_event.c`, `ux_memfd.c`, `ux_sock.c` in `kernel/addons/linux/` |
| The desktop's side | `user/comp/wl_fence.h` (dv-compositor) |

**A new system call, a new way to name a file or a new device in linux.ko needs a line in the fence too:** calls that `fence_call` does not list
answer `-ENOSYS`, paths go through `at_path`, addresses through `get_addr`, ioctls through `fence_ioctl`.

## Starting a program behind it

```c
struct dvf_policy p;
memset(&p, 0, sizeof p);
p.size = sizeof p;
p.flags = DVFP_WAYLAND | DVFP_SOUND | DVFP_RO_PROJECT;
strlcpy(p.project, "/var/lib/appkit/apps/my-timer", sizeof p.project);   /* and data, tmp, exec[] */
p.report_fd = -1;                                                        /* 0 would be a file */
long e = dv_fence(DVF_ENTER, &p);
if (e) { /* say one plain sentence and stop: never start it without the fence */ }
execve(app, argv, envp);                                                 /* the same pid, inside */
```

- **Walking in:** the program that starts the app forks; the child calls `DVF_ENTER` with a policy and then becomes the app. Once only, never out
  again, never wider. Every process it starts is born inside. When the process that called `DVF_ENTER` ends, all of the app ends.
- **Folders:** `project`, `data` and `tmp`, absolute paths of folders that exist (not `/`, not a home folder itself, nothing of the system's).
  `/tmp` inside is the policy's `tmp` folder. An app gets `DVFP_RO_PROJECT`: only a build writes in the project.
- **Open files:** 0, 1 and 2 must be `/dev/null`, a pipe, an app log or (with `DVFP_TTY`) a terminal; every other open file gets close-on-exec.
- **Caps:** `mem_mb`, `nproc` and `disk_mb`, or 0 for the defaults: 512 MB of memory for all its processes together, 48 processes and threads,
  256 MB that its files may grow by in one run.
- **Flags:** `DVFP_NET` (the internet), `DVFP_SOUND` (`/dev/snd/dvsnd`), `DVFP_TTY` (its own terminal), `DVFP_WAYLAND` (the desktop),
  `DVFP_RO_PROJECT`, `DVFP_BIG` (see "Large programs").
- **Reports:** with a pipe in `report_fd`, one line for each new kind of refusal, at most 40: `refused open /etc/passwd`, `refused internet`,
  `refused memory over 512 MB`. The names in them come from the app: treat them as a stranger's text.
- `DVF_ENTER`'s answers are listed in `fence.h`: `-ENOSYS` (this linux.ko has no fence), `-EAGAIN` (try later), `-EBUSY` (more than one thread),
  `-EPERM` (inside already), and the usual ones for bad arguments.

The other calls: `DVF_WATCH` (a server such as the compositor says that it asks about its clients), `DVF_ASK(pid)` (is this client fenced?),
`DVF_WHO(pid)` (the pid of the process that walked in with it).

## How it works

- **The mark** is entry 0 of the process's signal table, which the core keeps, fork copies and exec leaves alone: a pointer to the `struct fence`.
  For every other program a call costs one load and one test.
- **The list:** a fenced program's system call is on the list in `fence_call`, or it is refused.
- **Paths** are judged by their real name: every link followed, `..` gone, and that name goes to the file system. Links cannot be made inside, and
  a folder or a link cannot be renamed, so the name stays true between the look and the use.
- **Several threads:** what a call judged by an fd's number stays so until it is used. The open file of a call is held until the call returns
  (`fence_pin`); what counts as disk space changes one thread at a time (`fence_turn`); nothing gives up the processor between the look at a number
  and its use.
- **An open file counts as long as its name leads to it.** After each read and before each write through an fd, `fence_still` asks whether the
  file's name still leads to the same file; if not, the answer is `-ESTALE`. Mapped files have their name in `fence_names`: their pages are not
  read, written back or shared any more when it leads elsewhere (`fence_vouch`), and a fenced program gets no pages that only an ordinary program
  has mapped (`fence_shares`). A file the app renames keeps its numbers. `/tmp` and memory files keep what is open.
- **Refusals** go to whoever started the app (`report_fd`), and to the system log, each new one once and at most 24 for each app (30 a minute for
  all apps), without the names of your files (`fence_log_no`): the system's own names as they are, at most 4 parts and numbers as N
  (`open /proc/N/oom_adj`); in a home folder only a program's own dot folder (`open /home/*/.pki`), else `/home/*/(a file of the account)`;
  `a file on a drive`, `/tmp/*`, `a file elsewhere`; the system call's number; a socket's family, type and protocol.
- **Who walks in** gets a line in the system log too; a program that walks in again and again within a minute is only counted.

## The ways out, and what stops each

| Way out | What stops it |
|---|---|
| Any file outside: open, write, make, delete, rename, chmod, chdir, statfs | the real name must lie in the app's folders (read and write), or in `/usr`, `/lib` or the short list `fence_etc[]` (read). The answer to "does it exist" is refused too |
| `..`, links that lie there, `openat` from a folder, `/proc/self/fd/N/..` | the real name is judged |
| `/proc/self/root`, `/proc/self/cwd` and the like | of `/proc/self` and `/proc/PID` only the names in `fence_proc_own[]` are answered, and none leads elsewhere. One that comes later stays closed until it has a rule |
| Making a link, moving a folder with a link into place | refused; a folder's rename says `-EXDEV`, so `mv` and Python copy it |
| `/proc/self/exe` or `/proc/self/fd/N` opened again for writing | never more than fd N itself may; `fchmod` and `futimens` judge the file's name |
| A private file through `#include`, `#!`, an ELF interpreter, `/proc/PID/*` of others | the compiler stands inside too; only ELF files of the project and the policy's `exec` list start; the interpreter must lie in `/lib`, `/usr/lib` or the project; only its own processes are in `/proc` |
| `/bin/sh` and the other commands of the core, `dv_spawn` | refused |
| Devices | `null`, `zero`, `full`, `random`, `urandom`; `/dev/snd/dvsnd` with `DVFP_SOUND`, without the volume; `/dev/tty` with `DVFP_TTY` |
| Typing into the terminal (`TIOCSTI`), taking it over, choosing who is in front | refused: at a terminal only modes, size and "who is in front?" are answered |
| Signals to others, groups, stopping | its own processes only; no `SIGSTOP` |
| Sockets of this computer (the sound server, the updater, anything that listens) | it connects only to the socket of a process that called `DVF_WATCH`, and only with `DVFP_WAYLAND`; no socket of its own can listen |
| Open files handed over a socket | to the desktop only; pipes and memory files only, no sockets, epolls, files of the disk or devices; a memory file that comes in can only be read |
| A file that was deleted while it was open or mapped | the name must still lead to it (above) |
| The network | none without `DVFP_NET`. With it: every address (the internet, the home network and this computer), TCP and UDP, listening on a port too; it meets programs outside the fence and other fenced programs over TCP/UDP, never over files' sockets (AF_UNIX). Every app of DeviBuilder has `DVFP_NET`, as Discord and Chrome always had. Never raw packets or the network cards |
| Through the desktop: opening programs, files and addresses, posing as Settings, pictures of the screen, the clipboard | dv-compositor asks `DVF_ASK(pid)` and gives a fenced client what a window needs (`user/comp/wl_fence.h`). A server that never called `DVF_WATCH` cannot be reached at all |
| `mount`, reboot, the clock, add-ons, `ptrace`, `bpf`, another process's memory, the fence again | refused |
| Memory | a cap for all its processes together: all that is mapped and can be used, memory files, stacks, page tables. 8 GB of addresses and 8000 areas in each process; big `mprotect` and `madvise` calls go in pieces |
| Processes and threads | 48 together |
| Disk | its files may grow by 256 MB in one run, at least 4 KB for each new file; the last sixteenth of the disk (at most 256 MB) stays free |
| Kernel memory and tables that all share | 32 pipes and sockets in each process, 64 sockets, 24 internet sockets (32 for all apps; none when 44 of the network's 64 are in use), 1024 messages waiting, 1024 files watched, no epoll in an epoll in an epoll, 32 of the core's 128 timers for all apps |
| The log | 8 KB at once, then 1 KB a second of what it prints; 30 lines a minute about it |
| A wild thread pointer in `clone` (would stop the whole computer) | refused, **for every program** |
| Holding up a new linux.ko: `vfork` without a program, a connection nobody answers, a full pipe | the child is ended after 1.6 s, `connect` says `-EINTR`, a write is taken up again |

## Large programs (`DVFP_BIG`)

A program like Discord (Chromium: about ten processes that hand each other sockets, files and shared memory) would end within a second behind
the plain fence. With `DVFP_BIG` it runs. **Only for a program from a known maker that is chosen in the source, never for what a model wrote**;
without the flag nothing is different.

**Who may use it:** `/usr/bin/dv-discord` ([discord](discord.md)), `/usr/bin/dv-chrome` ([chrome](chrome.md)), `/usr/bin/dv-signal`
([signal](signal.md)) and one more app's starter. The names stand in `ux_fence.c` (`FENCE_BIG_BY` to `FENCE_BIG_BY4`), and linux.ko looks at
which file the asking process was started from; every other program gets `-EPERM`. What DeviBuilder builds is started by the app keeper, which
does not ask for the flag and is behind the fence by then; walking in goes once, and the starters above are not among the programs it may start.

**The starter** (`user/discord/dc_main.c`; for Chrome `user/chrome/cr_main.c`) starts one program, the maker's own in its folder, with options that
stand in the source, and never without the fence. The program cannot hand the starter a path, an option or a variable. The process that walks in
is the starter's own and only waits: Discord starts itself anew after its installation and after an update, and with the first process of a fence
all others end. The new one is born inside like every other process.

What the flag opens, and why that stays inside:

| Open | Why it stays inside |
|---|---|
| addresses without a limit, 60000 areas; 200 pipes and sockets a process, 1024 sockets, 40 for the internet | only a matter of the kernel's time and memory; the cap on used memory stays |
| open files, sockets and memory files between its own processes | the other end must belong to the same app (`fence_kin`), or to the same program started once more (the same project folder) |
| a socket of its own that listens: a path in its folders, under its real name | only its own processes may connect (`fence_apart`). No name without a path, no port |
| `/dev/shm` | the names get the app's number (`fence_shm`), so it sees no other program's; they go when it ends |
| links, folders that are renamed | none leads out of its own folder and its temporary folder: see "Links" below |
| files that were deleted while they are open | the drive keeps such a file until its last close, so it stays the program's own |
| the list of `/proc`; `capget`, `capset` | the numbers of all processes and nothing behind them; rights can only be given away |
| making a folder that is there already says "it is there" (`-EEXIST`), not "not allowed" | only where the program may ask that anyhow |
| playing and recording on the ALSA card (`/dev/snd/controlC0`, `pcmC0D0p`, `pcmC0D0c`), with `DVFP_SOUND` | of the controls it may only look (`fence_ioctl` has the list): the volume, the mute, the microphone's level and the choice of input stay yours. It records what the sound server gives, and the tray shows it: "Microphone in use by Discord" (the sound server asks linux.ko who walked in, `DVF_WHO`, and takes the starter's name, not one the program gives itself) |
| the webcams, `/dev/video0` to `/dev/video3` | V4L2 calls by number (`fence_v4l`): what the camera is, its formats and sizes, its buffers, start and stop. No control is set, no buffer is given to another program. One program at a time has a camera, and its light shows it |
| the list of `/dev`, and what `/sys/class/video4linux` says | only what it may open |
| the whole screen | dv-compositor decides, for a package's own program alone (never an app of DeviBuilder's): only the window in use, within 2 seconds after a click or a key, once each time. A notice lies over the picture for 5 seconds, "Discord fills the whole screen. Hold Esc for a second to leave.", and for 6 seconds the program can show no notice of its own. Esc held for a second always ends it (`fence_full` in `user/comp/wl_fence.h`) |
| a web link that you clicked opens in the web browser (Chrome, else Firefox) | dv-compositor decides, since it has the click: only within 2 seconds after a click or a key in a window of this very program, one address each time, four and then one in 2.5 seconds, `http` and `https` only, no control characters, 900 characters at most (`fence_link`). The address goes to the starter outside, which refuses this computer, the home network, names without a dot and names that lead there (`user/discord/dc_link.c`), and hands it to the browser as one word, never through a shell |

**Links.** Discord's voice module comes with one link that has `..` in it; without it Discord's installer stops. So `..` is allowed, and:

- a link can be made only in the program's own folder and its temporary folder, never in your Downloads;
- its target is a full name in one of these two, or has `..` only at its start and fewer times than the link lies deep;
- folders and links are never moved to where they lie less deep, nor from one of the two folders to the other; two names cannot be exchanged;
  there are no hard links;
- how deep is counted in the real folder, not in the name as written, and the look and the deed are one step for all threads and all starts of
  the program together.

**The name that was judged is the name that is used.** A file is judged by its real name, and the file system walks that name once more when the
call does its work. So while a judged name in one of the program's folders is in use, no link is made and nothing is moved, by any thread or any
start of a large program (`fence_using`, `fence_link_turn`). That goes for every call with a path, and it is the first lock; the rules for links
above are the second.

This is not Chromium's own sandbox: that one also separates the program's processes from each other; the fence keeps all of the program together
away from the rest of the computer. Whoever takes over the part that draws pages has what the program has: its sign-in, its messages, its folders.

## The graphics card for drawing (`DVFP_GPU`)

A large program (with `DVFP_BIG` only, else -EPERM) may draw with a card's render node, the way Mesa does on Linux: open `/dev/dri/renderD128..135`
(never `cardM`), list `/dev/dri`, read `/sys/dev/char/226:*`, make Linux's render-safe DRM requests and the driver's own (0x40..0x9F but DeviOS's
0x60), use and map its dma-bufs and sync_files (`/dev/dri/.share*`: DMA_BUF and sync_file requests) and pass them to the desktop. Refused: GEM_FLINK
and GEM_OPEN (other programs' buffers by number), mode setting, leases, master. The driver judges its own requests: every open file has its own GPU
memory space. An older linux.ko says -EINVAL to the flag; the starters then walk in without it and keep `--disable-gpu`. The whole list and the cards'
half: [gpu-unified.md](gpu-unified.md).

## A new linux.ko under a running app

The version that comes in may be one from before the fence, and any version finishes the calls that wait at its gate before it looks at a signal.
So `fence_hold`, called by the old version's exit, holds every fenced program still:

- `SIGKILL` is pending, and a thread in user mode on another processor is fetched out first;
- a call that waits gets a number no version knows (in the upper half of `rax`), and `rip` points nowhere.

A version that knows the fence takes all of it back first thing in its init (`fence_back`), before anything can run. Any other version answers
`ENOSYS`, and the app ends. Holding the programs takes some tens of microseconds; the whole swap a few milliseconds.

- **After a crash** of linux.ko nobody has held them; the next init does it, and the apps end, so the call that crashed is not made twice. No app
  starts for 3.5 minutes (after four crashes in ten minutes the loader gives up the Linux layer).
- **No app starts for 90 seconds** when a version without the fence was replaced by one with it: that one may come back.
- `FENCE_VER` must get another number when `struct fence` or the meaning of the mark changes; apps that run then end at the swap. The size of
  `struct fence` may change without that, but not its first two fields.

## What is still open

- **The disk cap counts for one run.** An app that is started again and again may fill more; the last part of the disk stays free.
- **The desktop:** what you copied, when you press Ctrl+V in the app's window; a title or a notice that says something false.
- **A temporary file that is deleted right after it was opened** (`tmpfile()`, Python's `TemporaryFile`) cannot be used on the disk by a plain
  fenced app: `-ESTALE`. One that is deleted at the end (`NamedTemporaryFile`) can.
- **After a swap to a version without the fence** the `struct fence` of the ended apps and their report pipes stay in memory (some hundred bytes
  and a pipe each).
- **An app can hold up a new linux.ko** for about 2 seconds, not longer.
- **An app can be a nuisance:** 48 threads that compute, 32 full pipes in each of 48 processes.
- **Discord and Chrome draw without the graphics card** until Debian's Mesa is installed (package lib-debian-gpu, [gpu-unified.md](gpu-unified.md)).
  The fence's half is there: `DVFP_GPU`, above.
- **An app you let out** ("Run NAME outside the fence", [keeper.md](keeper.md)): `appkit open` and its trial run do not walk in at all, so nothing
  here holds for it or for what it starts. Only your click on the keeper's card decides it, per app.
- **Never tried:** Firefox behind the fence (it is not meant for it), and more than one app at once for long.
