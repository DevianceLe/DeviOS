/* uxmod.h -- the Linux program layer as a module (linux.ko).
 *
 * Provider:  The core side is kernel/uxcore.c; the module is
 * kernel/addons/linux/linux_mod.c, which compiles linux.c (the Linux system calls,
 * signals, futexes, mmap, the file page cache, clone/exec/wait, /proc),
 * linux_fs.c (the file system calls) and elf.c (the ELF loader) into
 * /lib/modules/<KABI_HASH>/linux.ko.  Package sys-linux.
 *
 * WHAT STAYS IN THE CORE (it outlives any version of the module):
 *  - the objects: processes and threads (struct uproc / uthread, uproc.h,
 *    kmalloc'd), address spaces (vm.c), tasks (task.c), files and fds
 *    (proc.c, vfs: an fd of a kernel object is proc.c's struct pfile with an
 *    ops table and an object pointer, kobj.h);
 *  - the system call entry and exit (uentry.c) and each thread's K loop
 *    (ux_thread_loop, here in uxcore.c);
 *  - signal wake-ups (ux_signal_notify), ux_cur, ux_should_stop.
 *  The kernel objects themselves (sockets, epoll, eventfd, timerfd,
 *  signalfd, memfd, /dev/shm: ux_sock.c, ux_event.c, ux_memfd.c) are the
 *  module's (the Wayland server that used them left the
 *  kernel): kmalloc'd objects, their lists adopted, their ops tables named
 *  const objects (same address in every version), their code kept in memory.
 *  The module's own statics (the process list, the futex and park lists, the
 *  file page cache, the vDSO pages ...) are ADOPTED by the next version:
 *  module.c links the new code against the running version's data (modlive.h).
 *
 * HOW A LIVE RELOAD GOES (modreload linux, or a package update):
 *  1. module.c links the new file against the running data; a new version
 *     whose data layout differs waits until no Linux program runs.
 *  2. uxc_quiesce: new entries into the module park at the gate (the K loop
 *     before a system call; APs hand their fast system calls to CPU 0), and
 *     threads blocked in a restartable system call (read, poll, futex, wait4,
 *     epoll_wait, accept, recvmsg ...) are woken: ux_should_stop() says so,
 *     the call returns -EINTR and the gate marks it for a transparent restart
 *     (as SA_RESTART).  It waits until nobody is inside (3 s at most; else the
 *     reload is refused and nothing changed).
 *  3. The old instance goes (its code stays in memory: pointers to it stay
 *     valid), the new one starts and registers its ops: the parked threads go
 *     on, and every restarted call runs in the new code.
 *  A crash inside the module (any CPU) unwinds the thread to its gate, the
 *  module rolls back (or restarts) with the same data, and the thread's
 *  system call runs again: programs do not notice. */
#ifndef UXMOD_H
#define UXMOD_H
#include <stdint.h>
#include <stddef.h>
#include "uproc.h"

#define UXMOD_OPS_VERSION 2              /* 2: file_gone/kick_obj (the kernel objects moved in) */

struct module;
struct dbg_regs;
struct pfile;

/* what the module gives the core (linux_mod.c fills it; a newer core reads
 * only the first `size` bytes, an older module lacks the newer fields) */
struct uxmod_ops {
    uint32_t version, size;
    void (*check)(struct uthread *t);                         /* signals before user mode (may end the thread) */
    void (*trap)(struct uthread *t, int v);                    /* a system call or fault CPU 0 finishes */
    long (*put_ts)(struct uthread *t, uint64_t u, uint64_t ns, int ap);
    int  (*fast_syscall)(struct percpu *pc, struct uthread *t);   /* on an AP: 1 done, 0 CPU 0, 2 parked */
    int  (*unpark_kick)(struct uthread *t);
    struct uproc **all;                                        /* its list of every Linux process (next_all) */
    int  (*exec_main)(struct proc *p, const char *path, char **argv, char **envp);   /* never returns on success */
    uint64_t (*real_ns)(void);
    const char *version_str;
    /* 2: the kernel objects behind fds (ux_sock.c, ux_event.c,
     * ux_memfd.c) are the module's; proc.c reaches them through these */
    void (*file_gone)(struct pfile *f);                        /* kobj_file_gone: f's last reference goes (epoll forgets it) */
    void (*kick_obj)(const void *obj);                         /* kpoll_kick_obj: obj's readiness may have changed */
};

/* ---- for the module (kexports_ux.c exports these) ---- */
int  uxc_register(struct module *self, const struct uxmod_ops *ops);   /* at the end of init: open the gate */
void uxc_unregister(struct module *self);    /* exit without a handover: Linux programs can no longer run */
void uxc_task_exit(int code) __attribute__((noreturn));   /* task_exit from inside the module */
void ux_thread_task(void *arg);              /* a new thread's K task (clone) */

/* ---- for the core ---- */
int  uxc_fault(struct dbg_regs *r);          /* kern.c: a CPU fault inside the module: 1 = recovered */
const char *uxc_state(void);                 /* "linux 1.0 live", "not loaded" ... */
/* proc.c: an open file's last reference goes / a pipe's
 * readiness changed; nothing when no Linux layer is in (then no epoll set or
 * poll waiter exists either) */
void uxc_file_gone(struct pfile *f);
void uxc_kick_obj(const void *obj);

#endif /* UXMOD_H */
