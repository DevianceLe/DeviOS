/* task.h -- round-3 contract: how work runs.  Cooperative kernel tasks on
 * CPU 0, the main loop's poll registry (kloop), timers, and the helper that
 * puts work on another CPU.
 *
 * Users:    every package.
 *
 * THE MODEL (every package plans within it)
 *  1. CPU 0 owns all kernel state.  It runs the main loop (desktop_run, task
 *     0) and any number of cooperative kernel tasks.  A task runs until it
 *     blocks or calls task_yield(); there is no preemption in the kernel, so
 *     code on CPU 0 needs no locks.  Interrupts stay off (IF=0) except inside
 *     kloop_idle's `sti; hlt`; IRQ stubs only EOI (they wake the hlt).
 *  2. Drivers POLL.  Each driver registers a kloop poller at init; the main
 *     loop calls kloop_step() once per iteration, which runs every poller,
 *     the due timers, then each ready task once, and bumps the watchdog's
 *     heartbeat.  A poller returns nonzero while it has more work queued (so
 *     the loop does not sleep).  clock_init() programs the PIT to 1 kHz, so
 *     the idle hlt wakes at least every millisecond.
 *  3. Long work (DHCP, a DNS lookup, a TCP connect, a TLS handshake, an HTTP
 *     fetch, a format, an install, a shell command) runs in a TASK, written
 *     as straight-line blocking code: net_connect, tls_read, blk_write,
 *     task_sleep_ms ... block by yielding.  The desktop keeps drawing.
 *  4. Blocking calls are not allowed on task 0 (the main loop, kern_main,
 *     UI event handlers, pollers): task_in_main() is 1 there, and blocking
 *     APIs return -EAGAIN instead of waiting.  UI handlers spawn a task.
 *  5. Heavy pure computation (image decode, layout, a big inflate, RSA)
 *     may go to another CPU with task_offload(); the function may touch only
 *     its own buffers (plus klog and kmalloc, which are CPU-safe).  smp_run()
 *     (smp.h) stays the parallel-for that the compositor uses.
 *  6. A task loop that computes for long must call task_yield() at least
 *     every ~20 ms (the UI stays smooth) and never go 5 s without one (the
 *     watchdog panics after 10 s without a main-loop iteration).
 *
 * STUBS: before integration a package stubs this header in its
 * kernel/stub_<id>.c with weak symbols: task_spawn runs fn to completion at
 * once, task_yield/task_sleep_ms busy-poll the package's own pollers,
 * task_in_main returns 0, kloop_step runs the registered pollers. */
#ifndef TASK_H
#define TASK_H
#include <stdint.h>
#include <stddef.h>

/* Called from kern_main after smp_init: makes the running context task 0. */
void task_init(void);

#define TASK_NAME_MAX   24
#define TASK_STACK_DEFAULT (64 * 1024)

typedef void (*task_fn)(void *arg);

/* Start a task (it first runs on a later kloop_step).  stack_bytes 0 means
 * TASK_STACK_DEFAULT; stacks come from kmalloc and carry a canary checked
 * at every switch (a smashed canary panics "stack overflow in task <name>").
 * Returns the task id (> 0) or -ENOMEM.  Logs nothing. */
int  task_spawn(const char *name, task_fn fn, void *arg, size_t stack_bytes);
int  task_self(void);                /* 0 on the main loop */
int  task_in_main(void);             /* 1 where blocking is not allowed */
void task_yield(void);               /* on task 0: no-op */
void task_sleep_ms(uint32_t ms);     /* on task 0: returns at once */
__attribute__((noreturn)) void task_exit(int code);   /* returning from fn = task_exit(0) */
/* Wait for a task to end; its exit code into *code.  0, or -ESRCH. */
int  task_join(int tid, int *code);
int  task_alive(int tid);
/* Cooperative cancel: sets a flag the task polls with task_stop_requested()
 * (blocking calls in that task then return -EINTR). */
void task_request_stop(int tid);
int  task_stop_requested(void);
/* task_go_cpu0 moves the calling task to CPU 0 for its next run (before CPU-0-only work). */
void task_set_movable(int tid, int on);
void task_go_cpu0(void);

void  task_set_user(int tid, void *p);
void *task_user(int tid);

struct task_info {
    int      tid;
    char     name[TASK_NAME_MAX];
    char     state;                  /* 'R' ready/running, 'S' blocked, 'Z' ended */
    uint64_t cpu_us;                 /* time spent running */
    uint32_t stack_bytes, stack_peak;
};
int  task_list(struct task_info *out, int max);   /* task 0 included */

/* ------------------------------------------------------------ wait queues
 * A zero-initialised struct waitq is an empty queue. */
struct waitq { void *first; };
void waitq_wait(struct waitq *q);                     /* -EAGAIN semantics: returns at once on task 0 */
int  waitq_wait_ms(struct waitq *q, uint32_t ms);     /* 0 woken, -ETIMEDOUT, -EINTR, -EAGAIN on task 0 */
void waitq_wake_one(struct waitq *q);
void waitq_wake_all(struct waitq *q);
/* Block until cond(arg) != 0 (re-checked after every kloop_step) or the
 * timeout (0 = forever).  0, -ETIMEDOUT, -EINTR, or -EAGAIN on task 0. */
int  task_wait_until(int (*cond)(void *arg), void *arg, uint32_t timeout_ms);

/* ------------------------------------------------ disk waits
 * A task that waits for the disk SLEEPS: it blocks (its CPU and the big
 * kernel lock go to other tasks and programs) until cond(arg) != 0, which
 * CPU 0 re-checks every pass (and an AP that holds the lock, and kloop_busy
 * before CPU 0 halts), or until deadline_us (clock_us; 0 = none).  NOT
 * interruptible: a stop request does not end it (the disk may still be
 * writing into the caller's buffer).  The caller loops until its own state
 * says done.  0 after a sleep (or cond was already true); -EAGAIN where
 * nothing may block (the main loop, an AP job, a panic): spin instead. */
int  task_io_wait(int (*cond)(void *arg), void *arg, uint64_t deadline_us);
/* The disk layer brackets what a task holds there (a disk port, a file
 * system's operation lock): while the main loop waits for such a thing it
 * runs the tasks inside these brackets, and only them, until it is free
 * (task_io_leave of the last bracket sends a task run that way back to the
 * main loop).  No-ops outside tasks. */
void task_io_enter(void);
void task_io_leave(void);
/* The main loop (CPU 0) waiting for something a task in the disk layer
 * holds: one round of those tasks (and a waiting AP gets the lock).  Other
 * contexts: a pause. */
void task_io_drive(void);
/* The main loop waiting on the disk (a command, a busy port): halt until an
 * interrupt with the big kernel lock let go (programs' system calls go on
 * meanwhile, no other kernel task).  Elsewhere: a pause.  The us halted. */
uint64_t task_main_disk_halt(void);
/* A sleeping mutex (zero-initialised = unlocked).  A task that finds it held
 * sleeps; its holder may sleep on the disk.  The main loop never sleeps: it
 * runs the holder (task_io_drive) until it lets go; an AP job spins.  Not
 * recursive.  A holding task is inside task_io_enter's bracket. */
struct kmutex { volatile int locked; int owner; struct waitq q; };
void kmutex_lock(struct kmutex *m);
int  kmutex_trylock(struct kmutex *m);
void kmutex_unlock(struct kmutex *m);
/* file-system operation locks held now (xfs_oplock): a poll of the main
 * loop that can wait for its next round skips its disk read while one is */
extern volatile int task_disk_locks;
/* the main loop waited us on the disk for what: logged with where, when long */
void task_main_waited(const char *what, uint64_t us);
/* /proc/cpustat: the disk sleeps and the mutex waits since the last call */
int  task_io_text(char *b, size_t cap);

/* -------------------------------------------------------------- main loop */
typedef int (*kloop_fn)(void *arg);
/* Register a poller (at init; there is no removal).  Returns 0. */
int  kloop_add(const char *name, kloop_fn fn, void *arg);
/* One main-loop iteration's worth of background work (CPU 0 only). */
void kloop_step(void);
/* 1 while a task is ready, a timer is due, or a poller asked to be called
 * again: the main loop must not sleep. */
int  kloop_busy(void);
/* Sleep until the next interrupt unless kloop_busy() (sti; hlt; cli). */
void kloop_idle(void);

/* One-shot timers, run on CPU 0 from kloop_step (not in interrupt context).
 * Returns an id > 0. */
int  ktimer_start(uint32_t ms, void (*fn)(void *arg), void *arg);
void ktimer_cancel(int id);

int  smp_cpu_index(void);            /* 0 = the boot CPU */
/* Run fn(arg) on a free application processor, taken out of smp_run's pool
 * until fn returns.  Returns the CPU index, or -1 if none is free (fn did
 * not run).  The watchdog and the boot intro use this. */
int  smp_spawn_ap(void (*fn)(void *arg), void *arg);
int  smp_ap_running(int cpu);        /* 1 while fn still runs there */
/* From a task: run fn on a free AP and yield until it finishes; runs fn
 * inline when no AP is free or on task 0.  Returns 0. */
int  task_offload(void (*fn)(void *arg), void *arg);
/* Stop every other CPU (NMI); for panic only. */
void smp_halt_others(void);

/* --------------------------------------------------- legacy IRQ wake-ups
 * A driver may unmask its 8259 IRQ line (PCI config "interrupt line") so
 * the idle hlt wakes when the device interrupts.  The stub only EOIs; the
 * work still happens in the driver's poller, which must also clear the
 * device's interrupt status (a level-triggered line left asserted makes
 * every idle hlt return at once).  (kern.c, additive.) */
void irq_unmask(int irq);

#endif /* TASK_H */
