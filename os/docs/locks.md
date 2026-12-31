# File locks of Linux programs (linux.ko)

fcntl's `F_SETLK`, `F_SETLKW`, `F_GETLK`, the open-file locks `F_OFD_*` and `flock()` work as on Linux. Before they did, linux.ko
granted every lock: `F_SETLK`/`F_SETLKW` said 0, `F_GETLK` said `F_UNLCK`, `flock()` said 0. Two Firefox main processes could then
take one profile (Firefox's profile lock is an fcntl write lock on `.parentlock`) and move each other's cookie database aside as
damaged, and two processes writing one SQLite database in WAL mode lost rows and broke its index.

**The code:** `kernel/addons/linux/ux_lock.c` (linux.ko only; no core file). Hooks: `do_fcntl` and system call 73 in
`linux_fs.c`; close, dup2, dup3 and close_range in `linux_fs.c` (`plk_closing`); exec and `up_free` in `linux.c`
(`plk_exec`, `plk_up_gone`); `kobj_file_gone` in `ux_event.c` (`flk_gone`); `call_restarts` in `linux.c` (72, 73).

## What is there, as on Linux

| | fcntl `F_SETLK`, `F_SETLKW`, `F_GETLK` (5, 6, 7; the `*64` numbers are the same on x86-64) | `F_OFD_*` (36-38) | `flock()` |
|---|---|---|---|
| owner | the process (all its threads) | the open file (dup, fork share it) | the open file |
| range | bytes; `SEEK_SET/CUR/END`, length 0 = to the end, negative lengths | the same | the whole file |
| own locks | never in each other's way; split, merge and change type by range | the same, per open file | a second call changes the type (the old one goes first, as Linux) |
| meets | POSIX and OFD locks of others | POSIX and OFD locks of others | only `flock()` of other open files |
| goes | the process closes ANY descriptor of the file (close, dup2/dup3 over it, close_range, exec past a close-on-exec one), and at its end, also a killed or crashed one. exec keeps them; fork's child has none | with the last descriptor of the open file | with the last descriptor of the open file |

- `F_SETLK` in the way: `EAGAIN`. `flock(LOCK_NB)`: `EWOULDBLOCK`. A read lock needs the file open for reading, a write lock
  for writing (`EBADF`). `F_GETLK` with `F_UNLCK` is `EINVAL`.
- `F_GETLK` gives the first lock in the way with its range and `l_pid` (-1 for an OFD lock), or `F_UNLCK`; **the caller's own
  locks are never in its way**, so SQLite's WAL in one process sees `F_UNLCK`.
- **Waiting** (`F_SETLKW`, `F_OFD_SETLKW`, `flock` without `LOCK_NB`): a look every 10 ms. A signal ends it with `EINTR`, run
  again with `SA_RESTART`. Every 200 ms the call goes out to the gate and runs again by itself (`-EINTR` + `call_restarts`): fcntl
  and flock are not among the core's calls that a swap of linux.ko interrupts, so a wait without end would hold up every
  linux.ko update.
- **Limits:** 4096 POSIX and flock locks in the system, 256 of one process on one file (`ENOLCK`); the OFD ones keep their own
  (4096, 256 of one open file).
- **Left as they were:** locks on pipes, sockets, memory files and files without an inode number are granted, `F_GETLK` on them
  says `F_UNLCK`; `flock` on them says 0.

## Not done

- **`EDEADLK`:** two processes that each wait in `F_SETLKW` for the other's lock wait for ever (Linux says `EDEADLK`).
- Mandatory locks, leases (`F_SETLEASE` still says 0), `F_NOTIFY`.
- A descriptor that linux.ko closes on its own (the ELF loader's, the fence's) does not let the process's locks go; nor does a
  descriptor that another process closes after it was passed over a socket (it is that process's close).

## A live swap

The lists (`plk_all`, `plk_n`) are new variables: `tools/lkcompat.py` says everything is adopted. Locks that programs took
under a linux.ko from before were never written down (they were all granted), so they are not there after the swap: a Firefox
that ran before the update has no profile lock until it starts again. OFD locks (`flk_all`) are kept as they were.

## The fence

fcntl (72) and flock (73) were on `fence_call`'s list and in `fence_pin` already ([fence.md](fence.md)); nothing changed there.
A fenced app can take locks like any program, also a read lock or a `flock()` on a file it may only read: on Linux that is the same.

## How it was checked

34 checks between real processes (conflicts, `F_GETLK` with pid, split, merge, convert, `SEEK_END` with a negative length, release
on close of another descriptor, at a killed child's end, fork, exec with and without a close-on-exec descriptor, `F_SETLKW` waits
and wakes, OFD meets POSIX, flock `LOCK_EX`/`LOCK_SH`/`LOCK_NB`, flock against fcntl, fork shares flock): 23 of them failed before.
SQLite in WAL mode (one process with two connections, a write transaction that makes another process busy, two processes writing
300 rows each). And `ux_lock.c` itself on Linux with the kernel's calls played: 46 checks, also the 200 ms slices of a wait, the
limits and an owner that vanished.
