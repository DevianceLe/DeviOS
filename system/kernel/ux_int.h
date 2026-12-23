/* The interfaces for the rest of the kernel are kobj.h and wl.h. */
#ifndef UX_INT_H
#define UX_INT_H
#include "uproc.h"
#include "kobj.h"

/* ux_event.c */
long ux_sys_event(struct uthread *t, long nr);    /* epoll, eventfd, timerfd, signalfd, memfd_create; NEED_CPU0 = not ours */
int  ux_wait_interrupted(struct uthread *t);
int  ux_poll_sleep(struct uthread *t, uint32_t gen, uint64_t deadline_ms, int slow);
struct kpset;
int  ux_poll_sleep_set(struct uthread *t, uint32_t gen, uint64_t deadline_ms, int slow, const struct kpset *ks);
int  ux_temp_sigmask(struct uthread *t, uint64_t umask, uint64_t size);
extern const struct kobj_ops epoll_ops, eventfd_ops, timerfd_ops, signalfd_ops;

/* ux_memfd.c */
extern const struct kobj_ops memfd_ops;
struct memfd;
long ux_memfd_create(struct uthread *t, uint64_t uname, uint32_t flags);
long ux_memfd_fcntl(int fd, int cmd, uint64_t arg);          /* -ENOSYS: not F_ADD/GET_SEALS */
long ux_memfd_truncate(int fd, uint64_t len);                /* -ENOSYS: not a memfd */
long ux_memfd_fallocate(int fd, int mode, uint64_t off, uint64_t len);
long ux_memfd_pio(int fd, uint64_t off, void *kbuf, size_t n, int write);   /* -ENOSYS: not a memfd */
int  ux_shm_is(const char *abspath);
long ux_shm_open(const char *abspath, int flags, uint32_t mode, int cloexec);
long ux_fd_reopen(int fd, int flags, int cloexec);           /* open("/proc/self/fd/N") */
long ux_proc_open(const char *abs, int flags, int cloexec);  /* /proc/<tid>/stat...; -ENOSYS = not ours */
long ux_proc_getdents(struct uthread *t, int fd, uint64_t ubuf, uint64_t n);   /* an open /proc/PID or task directory; -ENOTDIR = not one */
const char *ux_proc_dirpath(int fd);                     /* its path, 0 = not one */
long ux_proc_stat(const char *abs, struct vfs_stat *st);    /* the same paths; -ENOSYS = not ours */
const char *ux_proc_exe(const char *abs);                   /* /proc/PID/exe: the file it runs, 0 = no such path or not known */
long ux_shm_unlink(const char *abspath);                     /* -ENOSYS: not /dev/shm */
long ux_shm_stat(const char *abspath, struct vfs_stat *st);  /* -ENOSYS: not /dev/shm */

/* ux_sock.c */
long ux_sys_sock(struct uthread *t, long nr);     /* the socket calls; NEED_CPU0 = not ours */
long ux_sock_ioctl(int fd, uint32_t req, uint64_t arg, struct uthread *t);   /* -ENOSYS: not a socket */
void ux_sock_init(void);

/* linux.c: futex keys of shared mappings */
int  ux_futex_shared_key(struct mm *mm, uint64_t uaddr, uint64_t *key);

#endif /* UX_INT_H */
