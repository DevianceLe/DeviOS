# Updating the Linux layer while programs run

`linux.ko`, the add-on that runs every Linux program ([linux-programs.md](linux-programs.md)), is replaced by a new version while those programs
run. In the usual case they notice nothing: their processes, open files, sockets and memory stay. This document says when that holds, what happens
when it does not, how the updater brings back what ended anyway, and how a developer checks a new `linux.ko` before it ships.

`linux.ko` comes in the package `sys-linux` (kind `module`, required). An update installs it like any add-on ([packages.md](packages.md),
[addons.md](addons.md)).

## What happens to running programs

`linux.ko` is a **live** add-on (`MOD_F_LIVE`, [`kernel/modlive.h`](../kernel/modlive.h)). The new version is linked against the running version's
variables and takes them over where they are: the process list, futex queues, the page cache, sockets, the fence's state. The log says

```
module: linux: N of M data sections adopted from the running version
```

| The new `linux.ko` | What happens to running programs |
|---|---|
| keeps every variable's size, its `state_version` and its `FENCE_VER` | **nothing**: it takes over at once. This is the usual case |
| has a variable of another size, or a new `state_version` (`LINUXKO_STATE` in `linux_mod.c`) | it is *incompatible*: it waits, trying again every 5 seconds, until no Linux program runs, and then loads with fresh data. With services that never stop, that is the next start. Nothing is ended |
| has another `FENCE_VER` ([`ux_fence.c`](../kernel/addons/linux/ux_fence.c)) | every program behind the fence ends, because the new version cannot read their fence ([fence.md](fence.md)) |
| crashes within 60 seconds of the swap | the version before comes back with the same data; the call that crashed ends, and the programs behind the fence end |

**How long the pause is:** around the swap, `quiesce()` stops new entries into `linux.ko` and waits until no thread is inside it, then `resume()` lets
them in again. That takes a few milliseconds. A thread that waits inside the layer (in `recv`, say) is woken to step out and runs its call again
afterwards; if one cannot be got out, the swap is refused for now (`busy: 1 inside the Linux layer: pid P tid T system call N`) and tried again.

Old versions' code is never freed: open files, hooks and kernel objects may still point at it, and that code stays correct because the data is
shared.

## Bringing back what ended anyway

For the two cases that do end programs (another `FENCE_VER`, a crash), the updater ([`user/software/sw_lxkeep.c`](../user/software/sw_lxkeep.c))
writes down what runs just before it hands `linux.ko` to the loader, looks again 5 seconds and 70 seconds after (past the 60 seconds in which a crash
brings the old version back), and brings back what is gone:

| What | How it is recognized before | How it comes back |
|---|---|---|
| services started by boot jobs (for example `netmount`, `jellyfin`) | the job's program runs | the boot job's command line again, as at a start of the computer (root, `HOME=/root`). Each service starts only what its own settings file says was on, so this is what the next start would do |
| machines of Virtual Machines | a QEMU behind `vm-NAME.pid` in the user's runtime folder | `dv-vm start NAME` as that user, with the machine's own file, once no process names that pid file any more |
| Chrome, Discord, Firefox, Prism Launcher | their processes | never started by the updater: one notice, "... closed during the update of the Linux layer. Open it again from Start." |

The log has one plain line for each thing brought back (`... the service jellyfin (its boot job)`, `... a virtual machine (dv-vm start, its own
file)`), never a machine's name. What cannot be brought back gives one notice.

**Virtual machines:** a QEMU that ended without its guest shutting down leaves the guest's disk as after a power cut; the next start is the guest's
own recovery (journal, fsck), the same as when this computer loses power. The danger would be two QEMUs on one image, so a machine is started only
when its pid file's process is gone and no process has that pid file on its command line. A QEMU that `dv-vm` does not know (one started by hand) is
not started; it gets the notice.

## For developers: keeping a new linux.ko compatible

`linux_mod.c` is one translation unit that includes `linux.c`, `linux_fs.c`, `elf.c` and the `ux_*.c` files. Every variable is its own section
(`.data.X`, `.bss.X`, with `-fdata-sections`, in gcc and in DeviOS's own compiler alike), and the new version adopts each section of the running one
that has the same name and size. A named constant object (`.rodata.X`, such as an ops table whose address identifies a kind of file) keeps its address
and gets the new contents.

Rules:

- **Do not change the size of an existing variable or struct that lives in a variable.** Add a new variable beside it instead (the socket table's
  growth in [sockets.md](sockets.md) is an example).
- **Raise `LINUXKO_STATE`** (`state_version`) when a struct that the layer keeps in memory between system calls changes shape (waits, caches,
  parked threads). That version then waits until no Linux program runs.
- **Put new variables at file level, with a name of their own, constant tables too.** A `static` variable inside a function is named `name.N` in the
  object, N counted over the whole translation unit. One new static local renumbers the ones after it, and those then start from zero in the new
  version, silently, because their old data is not found by name.
- Leave `FENCE_VER` alone unless the fence's own records change.

**Check before shipping:**

```sh
python3 tools/lkcompat.py OLD.ko kernel/mod/linux.ko
```

`OLD.ko` is the `linux.ko` that computers run now (take it from your feed: the `sys-linux` manifest names its SHA-256 in `files/`). It must end with
"everything is adopted"; otherwise it lists what would not be adopted and exits with 1. Compare builds made by the same compiler.
[`tools/lkcompat.py`](../tools/lkcompat.py) needs only `readelf`.

Test builds can set `-DLINUXKO_VERSION='"1.1"'`, `-DLINUXKO_STATE=2` (waits for idle), and `-DLINUXKO_CRASHTEST=1` (crashes in `uname`), `=2`
(in `getppid` on an application processor's fast path) or `=3` (in its start), to try each row of the table above.

## Limits

- The rollback after a crash within 60 seconds takes the old version back with the same data; the call that crashed ends, and so do the programs
  behind the fence.
- A live add-on that keeps crashing (more than 3 times in 10 minutes) is replaced by a version that was good before: Recovery's kept copy, then the
  file the last update replaced (`module: FAILED linux: its version keeps crashing; the one from ... takes its place`). Without one, it stays
  stopped and you get a notice ([addons.md](addons.md)).
- The updater does not start apps again by itself; it tells you which ones closed.
