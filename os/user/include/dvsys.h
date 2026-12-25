/* dvsys.h -- libdvsys: what a ring-3 DeviOS app needs from the system.
 *
 * Two halves:
 *  1. The kernel API names apps were written against while they ran in the
 *     kernel (klib.h's kmalloc/ksnprintf..., debug.h's klog, clock.h, vfs.h,
 *     task.h, sound.h, kcmdline_*): libdvsys implements them in ring 3, so an
 *     app's code converts mechanically.  Their declarations stay in those
 *     kernel headers; nothing is redeclared here.
 *  2. The calls below (dv_*): thin system calls for libdvwl and libdvui's
 *     backend. Linux x86-64 numbers and structs (the ABI, and the PC's
 *     Linux, where the same binaries run for tests).
 * Under musl only dvsys_linux.c changes.  No libc header is
 * included anywhere: everything builds with the OS's own cc and $(PCFLAGS). */
#ifndef DVSYS_H
#define DVSYS_H
#include <stdint.h>
#include <stddef.h>

/* ------------------------------------------------------------ system calls */
long dv_syscall(long nr, long a, long b, long c, long d, long e, long f);

long dv_read(int fd, void *buf, size_t n);
long dv_write(int fd, const void *buf, size_t n);
int  dv_open(const char *path, int flags, int mode);
int  dv_close(int fd);
int  dv_fcntl(int fd, int cmd, long arg);
int  dv_pipe2(int fds[2], int flags);
int  dv_ftruncate(int fd, long len);
int  dv_unlink(const char *path);
int  dv_rename(const char *from, const char *to);
int  dv_mkdir(const char *path, int mode);
int  dv_getpid(void);
int  dv_gettid(void);
void task_limit(uint64_t end_ms, int (*fn)(void));    /* how long this thread waits for the network at most */
int  dv_kill(int pid, int sig);
void dv_exit_group(int code) __attribute__((noreturn));
void dv_exit_thread(int code) __attribute__((noreturn));
const char *dv_getenv(const char *name);
extern char **dv_environ;
extern int dv_argc;
extern char **dv_argv;

#define DV_O_CLOEXEC   02000000
#define DV_O_NONBLOCK  04000
#define DV_O_WRONLY    01
#define DV_O_CREAT     0100
#define DV_O_TRUNC     01000
#define DV_O_APPEND    02000
#define DV_F_GETFL     3
#define DV_F_SETFL     4
#define DV_F_SETFD     2
#define DV_FD_CLOEXEC  1

/* memory */
#define DV_PROT_READ   1
#define DV_PROT_WRITE  2
#define DV_MAP_SHARED  0x01
#define DV_MAP_PRIVATE 0x02
#define DV_MAP_ANON    0x20
#define DV_MAP_FAILED  ((void *)-1)
void *dv_mmap(void *addr, size_t len, int prot, int flags, int fd, long off);
int   dv_munmap(void *addr, size_t len);
/* An anonymous shared-memory file of len bytes (memfd_create, else a file
 * under $XDG_RUNTIME_DIR unlinked at once): fd or -errno. */
int   dv_shm_create(const char *name, size_t len);

/* time */
uint64_t dv_mono_ns(void);
int      dv_sleep_ms(uint32_t ms);

/* poll */
#define DV_POLLIN   0x001
#define DV_POLLPRI  0x002
#define DV_POLLOUT  0x004
#define DV_POLLERR  0x008
#define DV_POLLHUP  0x010
#define DV_POLLNVAL 0x020
struct dv_pollfd { int fd; short events, revents; };
int dv_poll(struct dv_pollfd *fds, int n, int timeout_ms);

/* AF_UNIX sockets with fd passing */
#define DV_AF_UNIX       1
#define DV_SOCK_STREAM   1
#define DV_SOCK_CLOEXEC  02000000
#define DV_SOCK_NONBLOCK 04000
#define DV_MSG_DONTWAIT  0x40
#define DV_MSG_NOSIGNAL  0x4000
#define DV_MSG_CMSG_CLOEXEC 0x40000000
#define DV_SOL_SOCKET    1
#define DV_SCM_RIGHTS    1
struct dv_iovec { void *base; size_t len; };
struct dv_msghdr {
    void *name; uint32_t namelen;
    struct dv_iovec *iov; size_t iovlen;
    void *control; size_t controllen;
    int flags;
};
struct dv_cmsghdr { size_t len; int level; int type; };     /* then the data, 8-aligned */
struct dv_sockaddr_un { uint16_t family; char path[108]; };
int  dv_socket(int domain, int type, int proto);
int  dv_connect(int fd, const void *addr, uint32_t len);
long dv_sendmsg(int fd, const struct dv_msghdr *m, int flags);
long dv_recvmsg(int fd, struct dv_msghdr *m, int flags);

/* threads (clone + futex) */
int  dv_thread_spawn(void (*fn)(void *), void *arg, size_t stack);   /* tid or -errno */
void dv_futex_wait(volatile int *addr, int val, int timeout_ms);
void dv_futex_wake(volatile int *addr, int n);
struct dv_mutex { volatile int v; };
void dv_mutex_lock(struct dv_mutex *m);
void dv_mutex_unlock(struct dv_mutex *m);
int  dv_main_tid(void);

/* the number of CPUs this process may run on */
int dv_ncpus(void);

/* ------------------------------------------------------------ logging
 * klog() (debug.h) writes one line to stderr; markers (ui_mk) too.  The
 * session manager sends an app's stderr to the kernel log.  DVUI_LOG=path
 * appends to that file as well. */

/* the kernel's command-line keys (kcmdline_get ...): read from /proc/cmdline
 * when the kernel has it, then from $DV_CMDLINE ("key=value key2 ..."). */

#endif
