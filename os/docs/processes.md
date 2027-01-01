# Processes, threads and memory

How DeviOS runs a program: each Linux program is a process with its own address space, its threads run on every CPU, its memory comes in pages that
can go to swap, and a program that misbehaves is ended without taking the system down. This is the part of the Linux layer
([linux-programs.md](linux-programs.md)) that deals with processes; read it if you want to know what a program can rely on, or if you work on
`kernel/uentry.c`, `kernel/vm.c`, the swap add-on or `linux.ko`.

## What you see

| Tool | What it shows |
|---|---|
| `ps` | the processes |
| `free`, `/proc/meminfo` | memory and swap, in total |
| `swapon`, `swapoff`, `/proc/swaps` | the swap area |
| `memstat` | what every program and app has in RAM and swap (RSS, private, shared, PSS, swapped), and the totals |
| `memfg [PID or app]` | the foreground program, which reclaim and the out-of-memory handler spare (the compositor sets it when the focus changes) |
| `/proc/cpustat` | each CPU's time and the counters of the Linux layer and the kernel's lock |
| `/proc/<pid>/stat`, `status`, `statm`, `comm`, `task/` | what Linux programs read about a process and its threads |
| `/proc/calltrace` | where the time of a program's system calls goes (read the head of `kernel/addons/linux/ux_trace.c`) |
| `kill`, `pkill`, `killall` | signals |

A program that reads memory it may not touch (the kernel, a null or wild pointer) ends with SIGSEGV, as on Linux. The shell says so (status 139), and
the log has a line such as `linux: pid N tid N (segv): SEGV (vector 14) at rip ...`. The system goes on.

### Swap

At start DeviOS uses `swap=PATH` from the kernel command line, else `/swapfile` if it exists; the installer makes one. Kernel memory is never
swapped. When RAM and swap are both full, the program in the background that gives back the most (its private memory plus its
swapped pages) is ended. Never the foreground app's own process and never the desktop; when only the foreground app is left, its biggest child goes
(a browser's tab process, say). One at a time:

```
oom: out of memory (RAM and swap); killed pid 12 (memhog, app ...): 816 MiB private in RAM, 2047 MiB in swap
```

The shell says "Killed", and the rest goes on. Swap is the add-on `swap.ko` (package `mod-swap`), updated while it runs.

| Setting (kernel command line) | Default | Effect |
|---|---|---|
| `swap=PATH` | `/swapfile` | the swap file or block device |
| `vm.reserve_mb=` | 96 | memory that programs never get; it stays the kernel's |
| `proc.tee` | off | copies programs' standard output and error into the log |
| `smp.tasks=0` | 1 | kernel work stays on CPU 0 (below) |
| `linux.vdso=0` | 1 | programs get no vDSO and make a system call for the time |

## How it works

### A thread and its kernel half

A program thread (`struct uthread`, [`kernel/uproc.h`](../kernel/uproc.h)) is three things: its registers, its process's address space
(`struct mm`), and a kernel task, its **kernel half**.

- **User code runs on any CPU.** Every entry from the program (a system call, a fault, an interrupt) lands on that CPU's entry stack
  (`utrap_user` in `pm.asm`), switches to the kernel's page tables, saves the registers into the thread and returns to whoever started the run:
  the kernel half, or an application processor's scheduler loop ([`kernel/uentry.c`](../kernel/uentry.c)).
- **The kernel itself is one world under one lock.** Whoever runs kernel code (the main loop, a poller, a timer, a task) holds the big kernel lock,
  so kernel code needs no other lock and tasks switch only where they wait or yield ([`kernel/task.c`](../kernel/task.c),
  [smp-kernel.md](smp-kernel.md)). With `smp.tasks=1` (the default) an application processor may take the lock to run a thread's kernel half right
  where the thread trapped, instead of sending it to CPU 0.
- **Some calls need no lock at all** and run on the thread's own CPU: memory calls under the address space's own lock, futex wait and wake, the time
  (the vDSO answers `clock_gettime`, `gettimeofday`, `time` and `getcpu` in user mode, from a page the kernel keeps current), and the ids. With
  `/proc/lanes` on, reads, writes and waits on local sockets, eventfds and pipes do too ([smp-net.md](smp-net.md)). A parked wait whose time is up
  more than 1 ms ago is ended by the next application processor that passes through a system call (`pk_late_check`), so a kernel task that keeps
  CPU 0 or the kernel's lock no longer holds up every timer on the computer (Firefox paces its frames with such a timer); `/proc/lanes` counts them
  ("timed waits an AP ended"). Waits of the old way (a kernel task in poll) still need CPU 0.
- **File locks:** fcntl's `F_SETLK`, `F_SETLKW`, `F_GETLK` and `flock()` are real ([locks.md](locks.md)).
- **Everything else** (files, terminals, pipes' data, processes) runs in the kernel half with the ordinary kernel interfaces, and may wait like any
  task. Then the thread runs on.

The application processors share one run queue with 10 ms slices from the local APIC timer. When no application processor is free, threads run on CPU 0 and yield to the desktop every
few milliseconds.

### Address spaces

- **Each process has its own page tables** (one PML4). Slots 0 to 255 are the program's: the user half, up to `0x0000800000000000`.
- **The kernel is not mapped in a program's page tables**, except a small entry area at the top 2 GiB (slot 511): the IDT, the GDT, the TSSes, the
  entry code and the per-CPU entry stacks. Every entry from ring 3 switches CR3 to the kernel's tables, much like Linux's page table isolation.
- **The kernel reaches program memory by walking the program's page tables**; all RAM is identity-mapped in the kernel's own tables.
- PIE programs load at `0x555555554000`, the mmap area grows down from below `0x00007f0000000000`, and the main stack is 8 MiB below
  `0x00007ffffffff000`.

### Memory

[`kernel/vm.c`](../kernel/vm.c):

- **Frames** come from 2 MiB chunks of RAM taken on demand, as long as the kernel keeps `vm.reserve_mb` for itself. Each frame has a reference count
  (for copy-on-write) and, for a program page, its owner, so swap can find the page-table entry of a frame it wants to write out. Program pages and
  frames that cannot move (page tables, caches, buffers) come from separate chunks, so that frames in a row are found again for windows and DMA;
  program pages can be moved out of the way when none are.
- **fork is copy-on-write**; untouched pages are zero pages on demand. `MAP_SHARED | MAP_ANONYMOUS` memory stays shared across fork.
- **Faults run on any CPU.** On an application processor a fault never waits: if it needs a frame it cannot get, or swap I/O, the thread's kernel half
  retries it where it may wait.
- **Shared memory between processes:** memfds, `/dev/shm` objects and `MAP_SHARED` anonymous memory share their pages between processes; a futex
  word in such memory is keyed by its physical frame, so waits and wakes work between processes ([sockets.md](sockets.md) and
  [wayland.md](wayland.md) say who uses it).
- **Writable shared file mappings** (`MAP_SHARED` of a file with `PROT_WRITE`, up to 256 MiB a file): one set of pages per file, shared by every
  mapping. Written pages go back to the file on `msync`, before a read of the file, once a second and when the last mapping goes. A `write(2)` to the
  file does not reach a mapping that exists already.

### Swap

[`kernel/addons/disk/swap.c`](../kernel/addons/disk/swap.c):

- One swap area, a file or a whole block device, in 4 KiB slots.
- A clock over the frames picks pages that were not used lately (the accessed bit gives a second chance). They are written in batches of 64 pages
  with one TLB shootdown per address space, and paged back in on a fault with up to 64 pages around it read at once.
- `kswapd`, a kernel task, keeps a few MiB of frames free once the pool has reached the kernel's reserve.
- When RAM and swap are both full, `oom_kill` ends the background program that gives back the most (above).
- The swap file's I/O is done one request at a time.

### Signals

Signal handlers with masks, `SA_SIGINFO`, `SA_RESTART`, `SA_ONSTACK` with `sigaltstack`, `SA_NODEFER`, `SA_RESETHAND`; `SIGCHLD`; `EINTR` and restart
of interrupted calls; `sigsuspend`, `signalfd`. Signals are acted on in the kernel half right before the thread
goes back to user mode. `alarm`, `setitimer` and `getitimer` work for `ITIMER_REAL` (SIGALRM), one timer per process, kept over `execve` and not
given to a fork's child, as on Linux.

### Processes

`fork`, `vfork`, `clone` (threads with `CLONE_VM | CLONE_THREAD | CLONE_SETTLS` and the tid flags; `clone3` answers `ENOSYS`, and C libraries fall back
to `clone`), `execve` (also of `#!` scripts and of `/proc/self/exe`), `wait4`, `waitid`, `exit` and `exit_group`, process groups and sessions,
`setsid`, `getrlimit` and `prlimit`. A program may have up to 8,192 open files.

### Old 32-bit programs

DeviOS's earliest compiler output, flat i386 programs such as the old `cc.bin`, still runs through `int 0x80`, one at a time on CPU 0, on the
kernel's page tables.

## Limits

- `execve` from a program that has more than one thread answers `ENOSYS`.
- `ptrace` works for Linux programs (attach, seize, system call and signal stops, single steps, registers, memory): `strace` and
  `gdb` run (package dev-debug).
- `SIGTSTP` stops one thread, not the whole process.
- Only `ITIMER_REAL`; no `ITIMER_VIRTUAL` or `ITIMER_PROF`.
- The scheduler policy calls take only the normal policies.
- Swap-in is not fast; read-ahead by address is the next step.
