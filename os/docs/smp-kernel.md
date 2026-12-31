# Several processors: how the kernel uses them

DeviOS runs on every processor of the computer, but not every part of the kernel runs everywhere. This file says what runs where, which lock
guards what, and how to see where the time goes. Read it before you write kernel code that may run on more than one processor, or when a
program is slower than it should be.

The words: **CPU 0** is the processor that started the computer; the others are **APs**. A **task** is a cooperative kernel thread
(`kernel/task.c`); a program thread has a **K task** of its own, which does the kernel's part of its system calls.

## The model

| What | Where it runs | Under which lock |
|---|---|---|
| Programs' own code (ring 3) | the APs, from a run queue (`kernel/uentry.c`) | none |
| System calls of the fast set (memory, futex, clocks, sleeps, ids) | on the processor where the thread made the call | their own small locks |
| Reads, writes and waits on local sockets, eventfds and pipes, when lanes are on | on the processor where the thread made the call | `ln_lock` (pipes also `pipe_lk`) |
| Every other system call | the thread's K task: on CPU 0, or on an AP that takes the kernel lock | the kernel lock |
| The main loop, pollers, timers, the desktop's links | CPU 0 | the kernel lock |
| Kernel tasks marked movable | CPU 0, or an AP that takes the kernel lock | the kernel lock |
| Pure computation handed out (`task_offload`, `smp_run`) | any processor | none: only its own buffers |
| Interrupt handlers | any processor | none: they only set flags and acknowledge |

### The kernel lock

One lock, the big kernel lock (`bkl_*` in `kernel/task.c`), stands where "CPU 0 alone" stood before. Whoever runs the main loop, a poller, a timer
or a task holds it. So kernel code still needs no other lock against itself, and tasks still switch only where they block or yield.

- CPU 0 holds it, except while it halts (`kloop_idle`), between two pollers, and once a pass, when it lets the waiting APs in (`bkl_yield`,
  up to 80 microseconds together) before it wants the lock back.
- With `smp.tasks=1` (the default) an AP may take it to run a movable task: one that CPU 0 offered to an idle AP, or a program thread's K task
  right where the thread trapped (`task_run_here`), instead of sending it to CPU 0 and waiting for the next pass.
- **The hand-over** (`bkl_lock_ap`). A thread's call on an AP waits up to 40 microseconds while CPU 0 holds the lock, instead of giving up at
  once and taking the long way through CPU 0's queue (three interrupts between processors and two passes of the main loop). An AP that was
  offered a task waits while the offer stands, up to 250 microseconds, and goes back to its threads as soon as one is queued for it.
- **CPU 0 halts more.** When the main loop finds a movable task ready, it offers it to an idle AP and halts, and that AP takes the lock CPU 0
  lets go. A task stays CPU 0's when it is pinned, when no AP is idle, or when an AP gave its offer up. So the desktop's, the sound server's
  and other programs' kernel work leaves CPU 0, and CPU 0 is free for interrupts and the main loop.
- **Pinned to CPU 0:** the main loop, pollers, timers, and every task that is not marked movable (`task_set_movable`) or that asked for CPU 0
  (`task_go_cpu0`, before work that needs CPU 0's own state, such as its TSS for 32-bit programs).
- Each processor has its own current task and main context; `smp_cpu_index()` works on any stack (it reads `TSC_AUX`).
- `smp.tasks=0` on the command line keeps all kernel tasks on CPU 0.

### The fast set

`sys_fast()` in `kernel/addons/linux/linux.c` runs some calls on the processor where the thread trapped, without the kernel lock: `brk`, `mmap`,
`munmap`, `mprotect`, `madvise`, futex wait and wake, `clock_gettime`, `gettimeofday`, `time`, `nanosleep` and `clock_nanosleep` (the thread
is parked, as for a futex), the process and thread ids, and a few more. Memory calls take the address space's own lock (`mm->lock`); futexes and
parked sleeps take `fw_lock`. A call that turns out to need more answers `NEED`, and goes the old way through the K task.

- **Shared futexes** (without `FUTEX_PRIVATE_FLAG`, in a page that several processes map, such as a memfd) wait and wake here too, when their
  page is in memory: the key is the page itself, as Linux makes it. Before, every shared futex call took the kernel lock, about a hundred times
  slower than a private one.
- **`futex_waitv`** (call 449, Linux's wait for one of up to 128 futexes) parks the thread here as well, with its words' keys in a slot of its own
  (96 slots of 8 words, 8 of 128). Any wake of one of the words ends it: `FUTEX_WAKE`, `WAKE_BITSET`, `WAKE_OP`, the wake part of `CMP_REQUEUE`.
  The timeout is absolute, on `CLOCK_REALTIME` or `CLOCK_MONOTONIC`; a value that differs gives `EAGAIN`, a signal `EINTR` or a restart. A word
  whose page is not in, no free slot, or a pending signal: the old way, in the K task. Wine and Proton use this call for their waits ("fsync");
  without it every wait was a round trip to wineserver.

### Lanes

`kernel/addons/linux/ux_lane.c` and `ux_lane_poll.c` let the processor that runs a thread do some calls itself, under `ln_lock`, a small fair
lock (tickets) of its own:

- send, receive and read/write on connected local stream sockets and eventfds; `recvmsg` on a local stream socket with up to 8 pieces and
  `MSG_CMSG_CLOEXEC` (a message that carries files or credentials, or `MSG_PEEK`, goes the old way). Wayland programs read with `recvmsg`;
- read and write on pipes. The pipe's ring has a lock of its own in the core, `pipe_lk`, which the old way's `pipe_read` and `pipe_write`
  take too. A pipe with no reader (SIGPIPE), a blocking write that does not fit whole, writes over 64 KiB and a page that has to be faulted in
  go the old way. A core that got this as a live patch keeps pipes on the old way until its next start (`/proc/lanes` says so);
- `poll` and `ppoll` (without a signal mask) of up to 64 fds; `epoll_wait` and `epoll_pwait` (without a signal mask) of an epoll with at most 64
  items, when every item is a pipe's end, a connected local stream socket or an eventfd, and only level-triggered items are ready;
When nothing is ready, the thread parks on the objects and is woken by whoever changes them.

**When a kernel task waits for the object.** An event loop whose poll or epoll holds one fd that a lane cannot judge (a timerfd, a network
socket, inotify: Firefox, Chromium, Electron and GLib programs all do) waits as a kernel task, and only a holder of the kernel lock can wake one.
So before, every send, eventfd write or pipe write that would wake such a loop went the old way. Now the lane does the call all the same and
puts the object into a short list (`ln_dq`, 64 places); CPU 0's main loop does the wake-up with the lock, and the first entry wakes a halted
CPU 0 at once. A full list: the old way, as before. Closing a socket and a refused connect wake only the socket's own waiters and its peer's,
no longer every waiter on the computer. A lost wake-up costs a tenth of a second
(`LN_LOOK_NS`), not a hang. Everything else, and anything a lane is not sure about, goes the old way. `ux_lane.h` explains what `ln_lock`
protects.

**Lanes are off by default.** `echo 1 > /proc/lanes` turns them on until the next start, `linux.lanes=1` on the command line from the start.
Reading `/proc/lanes` says how many calls went which way. Programs behind [the fence](fence.md) with the large-program flag get lanes only
with `2`.

The network stack has a lock of its own and does part of its work on the APs: [smp-net](smp-net.md). Sockets in general: [sockets](sockets.md).

### Lock order

The kernel lock, then `ln_lock`, then `fw_lock`, then `mm->lock`. `pipe_lk` is taken after the kernel lock and `ln_lock`; nothing waits, faults or frees
while it is held. Nobody waits, frees files or queues a thread while holding `ln_lock`.

## Which AP gets a thread

The run queue (`kernel/uentry.c`) has two FIFOs under `rq_lock`: `rq[0]` for threads that come back from waiting and use little processor time,
which goes first; `rq[1]` for threads that used up a slice or more than an eighth of a processor lately. With no AP idle, a thread for `rq[0]`
takes the AP of a thread from `rq[1]`; a thread that has waited long in `rq[1]` goes first, so nothing starves. `sched.queues=1` on the command
line makes it one FIFO.

An idle AP is picked by `pick_idle_ap()`: the lowest AP whose core has nothing else to do and is not CPU 0's core; then the lowest that is not on
CPU 0's core; then the lowest. So the cores fill one by one, and the second thread of CPU 0's core comes last: CPU 0 holds the kernel lock most
of the time, and a busy neighbour on its core makes it slower for everybody. `smp_cpu_core()` in `kernel/smp.c` knows the cores from the APIC
ids (CPUID leaf 8000001Eh on AMD from family 17h, leaf 0Bh elsewhere); without that each processor counts as a core of its own.

## Rules for kernel code

From `kernel/task.h`, which describes the model in full:

- **No preemption in the kernel.** A task runs until it blocks or calls `task_yield()`. A loop that computes for long yields at least every
  20 ms or so, and never goes 5 seconds without; the watchdog panics after 10 seconds without a pass of the main loop.
- **Nothing blocks on task 0** (the main loop, pollers, UI handlers): `task_in_main()` is 1 there, and blocking calls return `-EAGAIN`. Spawn a
  task for long work.
- **Disk waits sleep** (`task_io_wait`), and give the processor and the kernel lock to others. `struct kmutex` is a sleeping mutex for state
  that is held across disk waits.
- **Pure computation** may go to another processor with `task_offload()`; it may touch only its own buffers, `klog` and `kmalloc`.
  `smp_run()` (`kernel/smp.h`) is a parallel-for over all processors.
- **Code that runs without the kernel lock** (the fast set, lanes, interrupt handlers, `smp_run` jobs) takes its own lock (`kspinlock`,
  `kernel/klib.h`) and keeps to the lock order. Interrupts stay off in the kernel except in the idle `sti; hlt`.
- **Long loops** that may run while a live patch comes are a small frame around a patchable body ([small-core](small-core.md)).

The panic path, the NMI watchdog and the live patcher's stop of all processors work the same with the lock: its holder is stopped between two
passes like every other processor ([core-swap](core-swap.md)).

## Starting programs and finding files

**Program images from the page cache.** `execve` used to copy every byte of a program's segments, and of its loader (musl's or glibc's), into the
new address space, 16 KiB at a time with the kernel lock held. A 4 MB program took 13 to 19 ms of waiting, bash about 6 ms. Now linux.ko maps
each loadable segment from the file's pages in the page cache (`exc_cache`, `exc_fill` in `linux.c`, `elf_map_segs` in `elf.c`): private, so the
first write to a page copies it, the rest of the last page zeroed, the pages after it anonymous. Nothing is copied. Correctness first:

- Only programs on the root's file system, and only when the root is ext4. A cached image keeps its file open, so a USB stick or another drive
  could not be unmounted while it is kept; and DeviOS's XFS does not keep a file that is still open after an update put a new one in its place.
- Only files whose modification time is at least 2 seconds old: the cache's key has seconds, so a program written twice in one second with the
  same size (`cc -o t t.c; ./t` in a loop) would otherwise get the old pages. Younger files are copied as before.
- All of a program's pages are read at its first start, and the last 32 programs' images are kept, so a running program does not read its file
  again unless memory ran short. A page read again first checks that the file is still the same: a program file written in place or removed
  meanwhile gives that program SIGBUS, never another file's bytes.
- Programs behind the fence, files over 1 GiB, and `/proc/execmap` 0 (or `linux.execmap=0` on the command line) take the old copy.
  `echo 0 > /proc/execmap` turns it off at once; running programs keep their pages.

**The path walk.** Each step of a path (`walk` in `kernel/vfs.c`) asked the file system three times for the attributes and once for the name,
each time with the file system's lock. Now it asks once for each: the answer to "is the next one a symbolic link" also says whether it is a folder.

## Wine and Proton

Wine (GE-Proton's Wine 11.1 among them) needs a few things from the Linux layer that other programs did not ask for. All of them are in
linux.ko, which is updated without a restart:

- **Its waits:** `futex_waitv` and shared futexes without the kernel lock ([the fast set](#the-fast-set)).
- **`personality`** (135): a value per process that fork and exec hand on. **`modify_ldt`** (154): reads give 0 bytes, writes `ENOSYS`, as on a
  Linux built without it; Wine says so and goes on. **`rt_sigqueueinfo`** (129) and **`rt_tgsigqueueinfo`** (297): the sender's `siginfo`
  reaches the handler.
- **A unix socket's file** stays a socket after its socket closed (it used to turn into a plain file). bind() marks the file, and stat shows it
  as `S_IFSOCK`.
- **An open file that was unlinked** says 0 links in `fstat`, `statx` with `AT_EMPTY_PATH` and `/proc/self/fd/N`; `fstatfs` of it asks the
  folder it was in, instead of `ENOENT`.
- **`write` and `pwrite` reach a `MAP_SHARED` mapping** of the same file: the bytes go into the shared pages before the file, and a store and a
  `pwrite` on one page no longer lose the `pwrite`. `ftruncate` to a shorter length zeroes the pages past the end. A private mapping of a file
  whose pages are shared already uses them (copied on its first write).
- **A `MAP_SHARED` mapping that reaches past the pages read when the file was first mapped** (one made longer with `mremap`, as SQLite's
  `PRAGMA mmap_size` does, or one made past the end of the file) no longer gives SIGBUS after the file grew: past its pages, the fill hook
  (`sm_fill`, no lock held) reads the file's size, and inside it the missing pages are read and the fault is tried again; past the end it is
  SIGBUS, as on Linux.
- To keep this cheap, linux.ko remembers the paths that each file with shared pages was mapped by (`sm_names`, 64 rows); a write through another
  path costs one hash, no file system call.

**Not yet:** 32-bit Windows code under WoW64 needs a Linux-like GDT and LDT entries (a core change); `timer_create` (222); `futex_waitv` behind
the fence; `readv`, `writev`, `splice` and `tee` on pipes and sockets go the old way; `sendfile`, `copy_file_range` and `splice` into a mapped
file, `O_TRUNC` and `truncate(path)` do not reach its shared pages (only `ftruncate` does).

## Seeing where the time goes

- **`/proc/cpustat`** (from linux.ko): program time per processor; what the kernel lock cost since the last read (CPU 0's waits, the APs' waits,
  their give-ups, the tasks run on APs); the system calls that took the old way, by number and by process; what each add-on's pollers cost
  CPU 0; why the main loop could not halt; the disk sleeps; and, with lanes, how many waits went without the lock and why the others did not.
  Also: how often CPU 0 handed the lock over and left tasks to APs at a halt; what `execve` cost and how many images came from the cache; and
  how long the path calls (name, stat, open, readlink, readdir) took.
- **`/proc/lanes`**: how many calls went which way, with a line for pipes (read, written, empty or full, parked, the old way, wake-ups handed
  on to CPU 0) and one for `futex_waitv` (parked, the old way, woken, timed out, value differed).
- **`cpu0:` lines in the log**: when CPU 0 stays over 80% busy for 30 seconds, linux.ko logs every 30 seconds what it did and what kept the main
  loop awake.
- **Task Manager** shows each processor's load ([task-manager](task-manager.md)).

## Limits

- Kernel work still goes through one lock. System calls of different threads that are not in the fast set or a lane take turns on it.
- Sockets of the network (outside net.ko's own work, [smp-net](smp-net.md)), `readv`/`writev` on pipes and sockets, and `ioctl` calls into
  drivers take the kernel lock. So do pipes' reads and writes when lanes are off.
- `execve` still walks the program's path three times (five for a script), and there is no cache of names yet: each step of a path asks the
  file system. `getdents64` asks it once per entry.
- The NVIDIA add-on builds its locks on the kernel lock and on tasks that give the processor away by themselves, so calls into it cannot leave
  the lock as it is.
- An epoll item with `EPOLLET` or `EPOLLONESHOT` that is ready goes the old way, which keeps its state.
- The main loop's own work (the compositor's and the sound server's kernel tasks when no AP takes them in time) stays on CPU 0.
