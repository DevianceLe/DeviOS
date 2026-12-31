/* linux_int.h -- internal: what linux.c and linux_fs.c share. */
#ifndef LINUX_INT_H
#define LINUX_INT_H
#include "uproc.h"

#define NEED_CPU0 (-100000L)          /* a syscall the caller cannot do here */

#define UARG0(t) ((t)->regs.rdi)
#define UARG1(t) ((t)->regs.rsi)
#define UARG2(t) ((t)->regs.rdx)
#define UARG3(t) ((t)->regs.r10)
#define UARG4(t) ((t)->regs.r8)
#define UARG5(t) ((t)->regs.r9)

/* linux_fs.c: files, directories, terminals, pipes, poll/select (CPU 0) */
long ux_sys_file(struct uthread *t, long nr);
void ux_fs_init(void);

/* linux.c */
uint64_t ux_real_ns(void);
int  ux_futex_wake(struct mm *mm, uint64_t uaddr, int n, uint32_t bits);
void ux_tee(int fd, const char *buf, size_t n);      /* proc.tee=1: program output to the log */

/* the core's (uxcore.c, uxmod.h): a new thread's K task */
void ux_thread_task(void *arg);

int ux_wait(struct waitq *q, uint32_t ms);              /* linux.c: proc_block, and a signal for this one thread ends it too */
int ux_sock_named(const char *abs);                     /* ux_sock.c (wg-laptop): a socket is bound to this path (stat: S_IFSOCK) */
/* wine-files: the file bind() makes for a unix socket is an empty plain file with this bit (S_ISVTX) as well: stat says
 * S_IFSOCK for such a file after its socket closed too, as Linux's socket node stays one (Wine: "... is not a socket") */
#define UX_SOCK_MARK 01000
#endif /* LINUX_INT_H */
