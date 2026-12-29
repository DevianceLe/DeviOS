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
| Reads, writes and waits on local sockets, eventfds and pipes, when lanes are on | on the processor where the thread made the call | `ln_lock` |
| Every other system call | the thread's K task: on CPU 0, or on an AP that takes the kernel lock | the kernel lock |
| The main loop, pollers, timers, the desktop's links | CPU 0 | the kernel lock |
| Kernel tasks marked movable | CPU 0, or an AP that takes the kernel lock | the kernel lock |
| Pure computation handed out (`task_offload`, `smp_run`) | any processor | none: only its own buffers |
| Interrupt handlers | any processor | none: they only set flags and acknowledge |

### The kernel lock

One lock, the big kernel lock (`bkl_*` in `kernel/task.c`), stands where "CPU 0 alone" stood before. Whoever runs the main loop, a poller, a timer
or a task holds it. So kernel code still needs no other lock against itself, and tasks still switch only where they block or yield.

- CPU 0 holds it, except while it halts (`kloop_idle`) and once a pass, when it lets a waiting AP in (`bkl_yield`, up to 50 microseconds).
- With `smp.tasks=1` (the default) an AP may take it to run a movable task: one that CPU 0 offered to an idle AP, or a program thread's K task
  right where the thread trapped (`task_run_here`), instead of sending it to CPU 0 and waiting for the next pass.
- **Pinned to CPU 0:** the main loop, pollers, timers, and every task that is not marked movable (`task_set_movable`) or that asked for CPU 0
  (`task_go_cpu0`, before work that needs CPU 0's own state, such as its TSS for 32-bit programs).
- Each processor has its own current task and main context; `smp_cpu_index()` works on any stack (it reads `TSC_AUX`).
- `smp.tasks=0` on the command line keeps all kernel tasks on CPU 0.

### The fast set

`sys_fast()` in `kernel/addons/linux/linux.c` runs some calls on the processor where the thread trapped, without the kernel lock: `brk`, `mmap`,
`munmap`, `mprotect`, `madvise`, futex wait and wake, `clock_gettime`, `gettimeofday`, `time`, `nanosleep` and `clock_nanosleep` (the thread
is parked, as for a futex), the process and thread ids, and a few more. Memory calls take the address space's own lock (`mm->lock`); futexes and
parked sleeps take `fw_lock`. A call that turns out to need more answers `NEED`, and goes the old way through the K task.

### Lanes

`kernel/addons/linux/ux_lane.c` and `ux_lane_poll.c` let the processor that runs a thread do some calls itself, under `ln_lock`, a small fair
lock (tickets) of its own:

- send, receive and read/write on connected local stream sockets and eventfds;
- `poll` and `ppoll` (without a signal mask) of up to 64 fds; `epoll_wait` and `epoll_pwait` (without a signal mask) of an epoll with at most 64
  items, when every item is a pipe's end, a connected local stream socket or an eventfd, and only level-triggered items are ready;
- pipes only by their state: reads and writes of pipes stay the old way.

When nothing is ready, the thread parks on the objects and is woken by whoever changes them. A lost wake-up costs a tenth of a second
(`LN_LOOK_NS`), not a hang. Everything else, and anything a lane is not sure about, goes the old way. `ux_lane.h` explains what `ln_lock`
protects.

**Lanes are off by default.** `echo 1 > /proc/lanes` turns them on until the next start, `linux.lanes=1` on the command line from the start.
Reading `/proc/lanes` says how many calls went which way. Programs behind [the fence](fence.md) with the large-program flag get lanes only
with `2`.

The network stack has a lock of its own and does part of its work on the APs: [smp-net](smp-net.md). Sockets in general: [sockets](sockets.md).

### Lock order

The kernel lock, then `ln_lock`, then `fw_lock`, then `mm->lock`. Nobody waits, frees files or queues a thread while holding `ln_lock`.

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

## Seeing where the time goes

- **`/proc/cpustat`** (from linux.ko): program time per processor; what the kernel lock cost since the last read (CPU 0's waits, the APs' waits,
  their give-ups, the tasks run on APs); the system calls that took the old way, by number and by process; what each add-on's pollers cost
  CPU 0; why the main loop could not halt; the disk sleeps; and, with lanes, how many waits went without the lock and why the others did not.
- **`cpu0:` lines in the log**: when CPU 0 stays over 80% busy for 30 seconds, linux.ko logs every 30 seconds what it did and what kept the main
  loop awake.
- **Task Manager** shows each processor's load ([task-manager](task-manager.md)).

## Limits

- Kernel work still goes through one lock. System calls of different threads that are not in the fast set or a lane take turns on it.
- Pipes' reads and writes, sockets of the network (outside net.ko's own work) and `ioctl` calls into drivers take the kernel lock.
- The NVIDIA add-on builds its locks on the kernel lock and on tasks that give the processor away by themselves, so calls into it cannot leave
  the lock as it is.
- An epoll item with `EPOLLET` or `EPOLLONESHOT` that is ready goes the old way, which keeps its state.
- The main loop's own work (the compositor's and the sound server's kernel tasks when no AP takes them in time) stays on CPU 0.
