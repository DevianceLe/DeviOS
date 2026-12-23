/* kobj.h -- kernel objects behind file descriptors.
 *
 *           linux.c / linux_fs.c (the Linux system calls), anything that
 *           wants an fd that is not a file, a pipe or a terminal.  The
 *           kpoll and kobj_file_gone calls below are linux.ko's: the core
 *           (proc.c) reaches them through uxc_kick_obj / uxc_file_gone
 *           (uxmod.h).
 *
 * MODEL
 *  - An open file (proc.c's struct pfile) of kind PF_OBJ carries an ops table
 *    and an object pointer.  p_read/p_write/p_lseek/p_fstat/poll/close of such
 *    an fd go to the ops.  The object lives until the last reference to its
 *    open file is dropped (close, exit, a received fd closed, the kernel's own
 *    reference put), then ops->release runs.
 *  - The open-file references (struct pfile *) can be held by the kernel: an
 *    fd in flight over a socket (SCM_RIGHTS), the Wayland server's copy of a
 *    client's shm pool, an epoll interest list entry (a weak reference that
 *    is dropped when the file goes away: kobj_file_gone).
 *  - Readiness: Linux poll bits (POLLIN 0x1, POLLPRI 0x2, POLLOUT 0x4, POLLERR
 *    0x8, POLLHUP 0x10, POLLRDHUP 0x2000).  Every state change of an object
 *    calls kpoll_kick(), which wakes every poll/select/epoll_wait waiter so it
 *    re-checks (CPU 0 is cooperative, so a check followed by kpoll_wait cannot
 *    miss a kick).  Objects that cannot kick (terminals, files, network
 *    sockets of the IP stack) are re-checked every few milliseconds.
 *  - Everything here runs on CPU 0 (a K task or task 0), like the rest of
 *    the kernel's state. */
#ifndef KOBJ_H
#define KOBJ_H
#include <stdint.h>
#include <stddef.h>
#include "klib.h"
#include "vfs.h"

#define KP_IN     0x0001
#define KP_PRI    0x0002
#define KP_OUT    0x0004
#define KP_ERR    0x0008
#define KP_HUP    0x0010
#define KP_NVAL   0x0020
#define KP_RDNORM 0x0040
#define KP_WRNORM 0x0100
#define KP_RDHUP  0x2000

struct kobj_ops {
    const char *name;                         /* "socket", "anon_inode:[eventfd]", "memfd" ... */
    int kind;                                 /* KO_* below */
    /* fflags: the open file's flags (O_NONBLOCK, O_ACCMODE); may block unless
     * O_NONBLOCK (return -EAGAIN) */
    ssize_t (*read)(void *o, void *buf, size_t n, int fflags);
    ssize_t (*write)(void *o, const void *buf, size_t n, int fflags);
    int     (*poll)(void *o);                 /* KP_* now; never blocks */
    int     (*stat)(void *o, struct vfs_stat *st);   /* st is pre-filled (mode 0600, ino) */
    int64_t (*seek)(void *o, int64_t off, int whence);
    void    (*release)(void *o);              /* the last reference went away */
    /* mmap of this fd: the file to map (memfd), or 0 with *err set (ENODEV:
     * not mappable, EPERM: sealed against a shared writable mapping) */
    struct vfile *(*mapfile)(void *o, int shared_write, int *err);
    /* EPOLLET: a number that changes whenever new input arrives (out 0) or
     * new room appears (out 1); 0 = only "became ready" counts as an edge */
    uint32_t (*seq)(void *o, int out);
    int (*slow)(void *o);                     /* 1: cannot kick now (pollers re-check every few ms) */
};
#define KO_SOCKET  1
#define KO_EPOLL   2
#define KO_EVENTFD 3
#define KO_TIMERFD 4
#define KO_SIGNALFD 5
#define KO_MEMFD   6

struct pfile;
struct proc;
/* proc.c */
int  proc_fd_new_obj(const struct kobj_ops *ops, void *obj, int oflags, int cloexec);  /* fd, -EMFILE, -ENOMEM (obj stays the caller's) */
const struct kobj_ops *proc_fd_ops(int fd, void **obj);   /* 0 unless fd is an object */
struct pfile *proc_pfile_new_obj(const struct kobj_ops *ops, void *obj, int oflags);   /* a reference, 0 = ENOMEM */
void *proc_fd_obj(int fd, const struct kobj_ops *ops);    /* the object if fd is one of ops, else 0 */
struct pfile *proc_fd_get(int fd);            /* a new reference to fd's open file, 0 = EBADF */
int  proc_pfile_install(struct pfile *f, int cloexec);      /* takes the reference: fd, or -EMFILE (reference not taken) */
void proc_pfile_get(struct pfile *f);
void proc_pfile_put(struct pfile *f);
int  proc_pfile_poll(struct pfile *f);
const struct kobj_ops *proc_pfile_ops(struct pfile *f, void **obj);
int  proc_pfile_kind(struct pfile *f);        /* proc_fd_kind's numbers: 1 file 2 pipe 3 tty 4 object */
int  proc_pfile_flags(struct pfile *f);
vfs_file *proc_pfile_vfs(struct pfile *f);
int  proc_fd_of(struct proc *p, struct pfile *f);   /* the fd number of f in p (0 = current), -1 */
uint32_t proc_pfile_seq(struct pfile *f, int out);   /* see kobj_ops.seq */
int  proc_pfile_slow(struct pfile *f);        /* files, terminals, objects whose slow() says so */
int  proc_fd_slow(int fd);
int  proc_fd_pipe_avail(int fd);              /* bytes waiting in a pipe read end (FIONREAD) */

/* ux_event.c (linux.ko): waking poll/select/epoll waiters */
void kpoll_kick(void);                        /* something's readiness may have changed (wakes every waiter) */
/* obj's readiness may have changed; wakes only the waiters that watch
 * obj (by a 64-bit mask of hashed object addresses), plus kpoll_wait's */
void kpoll_kick_obj(const void *obj);
/* what a waiter watches: up to KPSET_N objects exactly, more by hashed bits */
#define KPSET_N 16
#define KPOLL_ANY ((const void *)1)           /* "wake me for any kick" */
struct kpset { uint64_t mask; int n; const void *o[KPSET_N]; };
void kpset_add(struct kpset *s, const void *obj);   /* 0: nothing (cannot kick), KPOLL_ANY: any kick */
const void *proc_pfile_kobj(struct pfile *f); /* proc.c: what f's kicks name, 0 or KPOLL_ANY */
const void *proc_fd_kobj(int fd);
/* as kpoll_wait, but woken only by kicks of the objects in s (and kpoll_kick) */
int  kpoll_wait_set(uint32_t gen, uint32_t ms, const struct kpset *s);
uint32_t kpoll_gen(void);
/* block (a task, signal-aware through proc_block) until a kick after gen, or
 * ms (0 = no limit): 0, -ETIMEDOUT, -EINTR */
int  kpoll_wait(uint32_t gen, uint32_t ms);
void kobj_file_gone(struct pfile *f);         /* f's last reference is going (epoll drops it); proc.c: uxc_file_gone */

#endif /* KOBJ_H */
