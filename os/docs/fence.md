# The fence: apps that nobody has read

An app that a language model wrote runs as root like everything in DeviOS. The fence keeps it in: it reads what a program
needs, writes in its own folders, draws its window, plays sound, and nothing else. The same fence stands around the compiler
that builds it. It is part of linux.ko (a live module): no change of the core, module ABI hash unchanged.

- **For callers:** `user/include/fence.h` says how to start an app behind it, what the app may do and what is different for it.
- **The code:** `kernel/addons/linux/ux_fence.c`, included last by `linux_mod.c`; `ux_fence.h` before the others.

## How it works
- **Walking in:** the program that starts the app forks, the child calls ENTER with a policy and then becomes the app (same
  pid). Once only, never out again, never wider. Every process it starts is born inside. When the first one ends, all end.
- **The mark** is entry 0 of the process's signal table, which the core keeps, fork copies and exec leaves alone: a pointer to
  the `struct fence`. For every other program a call costs one load and one test.
- **The list:** a fenced program's call is on the list of `fence_call`, or it is refused.
- **Paths** are judged by their real name: every link followed, `..` gone, and that name goes to the file system. Links cannot
  be made inside, a folder and a link cannot be renamed, so the name stays true between the look and the use.
- **Several threads:** what a call judged by an fd's number stays so until it is used. The open file of a call is held until the
  call returns (`fence_pin`); what counts as disk space changes one thread at a time (`fence_turn`); nothing gives up the CPU
  between the look at a number and its use.
- **An open file counts as long as its name leads to it.** The disk gives the place of a deleted file to the next new one at
  once, also while a program has it open or mapped (`xfs_write.c`: `destroy`), so a number or a mapping could lead to a file
  somebody else made later. After each read and before each write through one, `fence_still` asks whether the file's name still
  leads to that place; if not, the answer is -ESTALE. Mapped files have their name in `fence_names`: their pages are not read,
  not written back and not shared any more when it leads elsewhere (`fence_vouch`), and a fenced program gets no pages that only
  an ordinary program has mapped (`fence_shares`). A file the app renames keeps its numbers. /tmp and memory files keep what is open.
- **Refusals** go to whoever started the app, one line for each new one (`report_fd`), and to the system log once for each
  kind, without a name: "fence: pid 57 was refused: open".
- **Who walks in** has a line in the system log too.

## The ways out, and what stops each
| Way out | Stop |
|---|---|
| any file outside: open, write, make, delete, rename, chmod, chdir, statfs | the real name must lie in the app's folders (read and write), or in `/usr`, `/lib` or the short list `fence_etc[]` (read). Also refused is the answer to "does it exist" |
| `..`, links that lie there, openat from a folder, `/proc/self/fd/N/..` | the real name is judged |
| `/proc/self/root`, `/proc/self/cwd` and the like, of its own process too | not there: of /proc/self and /proc/PID only the names in `fence_proc_own[]` are answered, and none of them leads to another place. linux.ko has no such links today; one that comes later stays closed until it has a rule |
| making a link, moving a folder with a link into place | refused; a folder's rename says -EXDEV, so mv and Python copy it |
| `/proc/self/exe` or `/proc/self/fd/N` opened again for writing (the interpreter, the desktop's keymap) | never more than fd N itself may; fchmod and futimens judge the file's name |
| a private file through `#include`, `#!`, an ELF interpreter, `/proc/PID/*` of others | the compiler stands inside too; only ELF files of the project and the policy's list start; the interpreter must lie in /lib, /usr/lib or the project; only its own processes are in /proc |
| `/bin/sh` and the other commands of the core, dv_spawn (would start a program without the mark) | refused |
| devices | null, zero, full, random, urandom; `/dev/snd/dvsnd` with DVFP_SOUND, there without the volume; `/dev/tty` with DVFP_TTY |
| typing into the terminal (TIOCSTI: a command for the shell behind the app), taking it over, who is in front | refused: at a terminal only modes, size and "who is in front?" are answered. What the terminal types back by itself (`reply` in term_vt.c) is fixed text and the cursor's place, nothing an app can choose |
| signals to others, groups, stopping | its own processes only; groups are counted by the fence itself; no SIGSTOP |
| sockets of this computer (dv-sound, the updater, anything that listens) | connect only to the socket of a process that called WATCH, only with DVFP_WAYLAND; no socket of its own can listen |
| open files handed over a socket | to the desktop only; pipes and memory files only, no sockets, no epolls, no files of the disk, no devices; a memory file that comes in can only be read |
| a file that was deleted while it was open or mapped, or while another program had it mapped: other programs' new files come to lie in its place | the name must still lead to it, see above; its room on the disk counts as free at once, and nothing more goes into it (since the drivers keep such a file until its last close, ext4 with Build 267 and XFS after it, the room is really free only then) |
| the network | none without DVFP_NET. With it: public addresses and the name servers of /etc/resolv.conf; never this computer, the home network (whatever numbers it has), a port of its own, raw packets, the network cards |
| through the desktop: opening programs, files and addresses, posing as Settings, pictures of the screen, the clipboard | dv-compositor asks ASK(pid) and gives a fenced client what a window needs (`user/comp/wl_fence.h`). One that does not ask is not reached at all: it never called WATCH |
| mount, reboot, clock, modules, ptrace, bpf, another process's memory, the fence again | refused |
| memory | cap for all its processes together (512 MB): all that is mapped and can be used, memory files, stacks, page tables. 8 GB of addresses and 8000 areas in each process, big mprotect and madvise calls in pieces (each would keep the kernel for minutes) |
| processes and threads | 48 together |
| disk | its files may grow by 256 MB in one run, at least 4 KB for each new file; the last sixteenth of the disk (at most 256 MB) stays free |
| kernel memory and tables that all share | 32 pipes and sockets for each process, 64 sockets, 24 internet sockets (32 for all apps; none when 44 of the network's 64 are in use), 1024 messages waiting, 1024 files watched, no epoll in an epoll in an epoll, 32 of the core's 128 timers for all apps (more timerfds work, slower) |
| the log | 8 KB at once, then 1 KB a second of what it prints; 30 lines a minute about it |
| a wild thread pointer in clone (would stop the whole computer) | refused, **for every program** |
| holding up a new linux.ko: vfork without a program, a connection that nobody answers, a full pipe | the child is ended after 1.6 s, connect says -EINTR, a write is taken up again |

## Large programs (DVFP_BIG)
A program like Discord (Chromium: ten processes that hand each other sockets, files and shared memory) ended within a second behind the fence: "memory over
8192 MB of addresses". With `DVFP_BIG` it runs. **Only for a program from a known maker that the owner chose, never for what a model wrote**; without the flag
nothing is different.

**Who may use it:** `/usr/bin/dv-discord` and `/usr/bin/dv-chrome` (Google Chrome), and nobody else. The names stand in linux.ko (`FENCE_BIG_BY`,
`FENCE_BIG_BY2`), and linux.ko looks which file the process that asks was started from; every other program gets -EPERM . What DeviBuilder builds is started by the app keeper, which does not ask for it, and it is behind the fence by then: walking in goes once, and
/usr/bin/dv-discord and /usr/bin/dv-chrome are not among the programs it may start.

**The starter** (`user/discord/dc_main.c`; for Chrome `user/chrome/cr_main.c`, which starts Google's `chrome` of the current version, listed in the policy's `exec`) starts one program, Discord's own in Discord's folder, with options that stand in the source, and never without the fence. Discord cannot hand
it a path, an option or a variable. The process that walks in is the starter's own and only waits: Discord starts itself anew after its installation and after an update, and with the first
process of a fence all others end. The new Discord is born inside like every other process .

What the flag opens, and why that stays inside:

| Open | Why it stays inside |
|---|---|
| addresses without a limit, 60000 areas; 200 pipes and sockets a process, 1024 sockets, 40 for the internet | only a matter of the kernel's time and memory; the cap on used memory stays |
| open files, sockets and memory files between its own processes | the other end must count for the same app (`fence_kin`), or for the same program started once more (same project folder) |
| a socket of its own that listens: a path in its folders, under its real name | only its own processes may connect, nobody from outside (`fence_apart`). No name without a path, no port |
| /dev/shm | the names get the app's number (`fence_shm`), so it sees no other program's |
| links, folders that are renamed | none leads out of its own folder and its temporary folder, whatever is moved: see "Links" below |
| files that were deleted while they are open | the disk keeps such a file until its last close |
| the list of /proc; capget, capset | the numbers of all processes, and nothing behind them; rights are only given away |
| making a folder that is there already says "it is there" (-EEXIST) and not "not allowed" | only where the program may ask that anyhow |

Also these: sound with `DVFP_SOUND`, links with `DVFP_WAYLAND`, the webcams for every large program:

| Open | Why it stays inside |
|---|---|
| playing and recording on the ALSA card: `/dev/snd/controlC0`, `/dev/snd/pcmC0D0p`, `/dev/snd/pcmC0D0c` | of the controls it may only look (`fence_ioctl` has the list): each call that sets a value, locks one, or takes another card is refused, so the volume, the mute, the microphone's level and the choice of the input stay the owner's. It records what dv-sound gives, and the tray shows it: "Microphone in use by Discord" (dv-sound asks linux.ko who walked in, `DVF_WHO`, and takes the starter's name, not one the program gives itself). The card itself (`/dev/snd/dvcap`), timers and other cards stay shut |
| the webcams: `/dev/video0` to `/dev/video3`, reading and writing | V4L2 calls by number (`fence_v4l`): what the camera is, its formats and sizes, its buffers, start and stop. No control of the camera is set, no buffer is given to another program (EXPBUF), nothing else is asked of the device. One program at a time has a camera, and its own light shows it |
| the list of `/dev`, and what `/sys/class/video4linux` says (the cameras' names and numbers) | the list has only what it may open: null, zero, full, random, urandom, video0 to 3 |
| a web link that the owner clicked opens in Firefox | dv-compositor decides, which has the click from the mouse itself: only within 2 s after a click or a key in a window of this very program, one address for each, four and then one in 2.5 s, http and https only, no control characters, 900 characters at most (`fence_link` in `user/comp/wl_fence.h`). It opens nothing: the address goes to the starter outside, which refuses this computer, the home network, names without a dot and names that lead there (`dc_link.c`), and hands it to Firefox as one word, never through a shell. Not looked at: where a name leads by IPv6, and where the page itself sends Firefox on to |

**Links.** Discord's voice module comes with one link that has `..` in it (`node_modules/.bin/proto-loader-gen-types`); without it Discord's installer stops. So `..` is allowed, and:
- a link can be made only in the program's own folder and its temporary folder, never in the owner's Downloads;
- its target is a full name in one of these two, or it has `..` only at its start and less often than the link lies deep. Later in the name there is none: behind another link it would count from elsewhere;
- folders and links are never moved to where they lie less deep, nor from one of the two folders to the other; two names cannot be exchanged; hard links are not there;
- how deep is counted in the real folder, not in the name as written, and look and deed are one step for all threads, and for all starts of the program together.

**The name that was judged is the name that is used.** A file is judged by its real name, and the file system walks that name once more when the call does its
work. So while a judged name in one of the program's folders is in use, no link is made and nothing is moved, by any thread and any start of a large program
(`fence_using`, `fence_link_turn`): whoever wants to waits until those calls are over. That goes for every call with a path (opening, making, emptying, asking
for a size, starting a program, a socket's name), and it is the first lock; the rules for links above are the second. A *folder* with somebody else's link in
it could be moved into the place of one that had just been judged. Without this lock a test program could read and empty files outside within seconds; with it nothing, in 60 seconds of trying. A link that somebody outside put there stays where it is and is
judged by where it leads, like every other one.

It is not Chromium's own sandbox: that one also separates Discord's processes from each other, this one keeps all of Discord together away from the rest of the computer. Whoever takes over the
part that draws pages has what Discord has: its sign-in, its messages, its folders.

## A new linux.ko under a running app
The version that comes in may be one from before the fence, and any version finishes the calls that wait at its gate before it
looks at a signal. So `fence_hold`, called by the old one's exit, holds every fenced program still:
- SIGKILL is pending, and a thread that is in user mode on another CPU is fetched out first (it cannot go back in with that);
- a call that waits gets a number no version knows (in the upper half of rax), and rip points nowhere.

A version that knows the fence takes all of it back as the first thing in its init (`fence_back`), before anything can run. Any other
one answers ENOSYS, and the app ends. Measured: 13 fenced programs are held still in 15 to 41 microseconds; the whole swap takes about 3 ms.

**After a crash** of linux.ko nobody has held them; the next init does it then, and the apps end, so the call that crashed is
not made twice (four crashes within ten minutes, and module.c gives up the Linux layer). No app starts for 3.5 minutes.

**No app starts for 90 seconds** when a version without the fence was replaced by one with it: that one may come back within 60.

`FENCE_VER` must get another number when `struct fence` or the meaning of the mark changes. Apps that run then end at the swap.
The size of `struct fence` may change without that (it is allocated), but not its first two fields.

## What is still open
- **The disk cap counts for one run.** An app that is started again and again may fill more (the last part of the disk stays free).
- **The desktop:** what the owner copied, when they press Ctrl+V in the app's window; a title or a notice that says something false.
- **A temporary file that is deleted right after it was opened** (`tmpfile()`, Python's `TemporaryFile`) cannot be used on the disk:
  -ESTALE. One that is deleted at the end (`NamedTemporaryFile`) can.
- **An ordinary program that goes on writing into a file it has deleted** writes into whatever lies there now, also into an
  app's new file, and the app could read it. An app cannot bring that about, only wait for it.
- **After a swap to a version without the fence** the `struct fence` of the ended apps and their report pipes stay in memory (some
  hundred bytes and a pipe each).
- **An app can hold up a new linux.ko** for about 2 seconds, not for longer.
- **An app can be a nuisance:** 48 threads that compute, 32 full pipes in each of 48 processes (64 KB each).
- **Discord draws without the graphics card**: the fence has no /dev/dri, and the compositor takes no pictures of a card from a fenced program. It would take
the render device (its own memory
  only: no GEM names, no other program's buffers, a cap on its work, and a hung card reset without the desktop) and dma-bufs from a fenced client in
  `wl_dmabuf.c`. The card reads and writes memory by itself, so gpu.ko has to be read for this first.
- **Never tested:** Firefox behind the fence (not meant for it), more than one app at once for long.
