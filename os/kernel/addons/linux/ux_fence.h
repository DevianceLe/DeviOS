/* ux_fence.h -- what linux.ko's other files call for a program behind the fence (ux_fence.c; the rules:
 * docs/fence.md).  Included before linux.c and only declares, so no static of an older version moves.
 *
 * The mark is entry 0 of a process's signal table (no signal has that number): fork copies it, exec keeps it, and a
 * new version of linux.ko finds it, as the table lies in the core's memory.  A program without a fence pays one load
 * and one test at each hook, and there is one hook on the way of a call that names no path. */
#ifndef UX_FENCE_H
#define UX_FENCE_H
#define FENCE_QUEUE    1024                       /* messages of a fenced app waiting in a socket: one of a single byte costs 200 */
#define FENCE_ONCE     (64 << 20)                 /* bytes a call of it reads or writes at most: a new version waits for it */
#include "uproc.h"
#include "../../../user/include/fence.h"

struct fence;
struct usock;
static int fence_lane(struct uthread *t);                     /* smp-linux: 1: t's program is fenced and may use the calls without the kernel's lock: a large program from a known maker (DVFP_BIG) while /proc/lanes says 2 */
struct saddr;
struct memfd;
struct epoll;
struct phdr;
#ifndef ESTALE
#define ESTALE 116
#endif
#define UFENCE(up) ((struct fence *)(uintptr_t)(up)->sa[0].handler)
#define FENCED(t) __builtin_expect((t)->up->sa[0].handler != 0, 0)

static long fence_sys(struct uthread *t);                     /* DV_SYS_FENCE of a program without a fence */
static int  fence_fast(struct uthread *t);                    /* an AP's own path (no kernel lock): 1 may run there */
static long fence_call(struct uthread *t, long nr, struct pfile **pin);           /* each call of a fenced program: NEED = go on, else its answer */
static void fence_used(struct uthread *t);                    /* its call is over: what it judged may be moved again */
static int  fence_path(struct uthread *t, char *abs);         /* at_path: abs becomes the real path; 0 or -errno */
static long fence_exec(struct uthread *t, char *path, size_t cap);     /* execve: may this file be started? path becomes the real one */
static long fence_exec_elf(struct uthread *t, int kind, char *full);   /* the same once more for what will really be loaded */
static int  fence_elf(struct mm *mm, const struct phdr *ph, int n, const char *interp);   /* elf_load: its size, its interpreter */
static int  fence_hides(void);                                /* 1: no names of this program's files in the log */
static long fence_clone(struct uthread *t, uint64_t flags);
static void fence_born(struct uproc *up);                     /* a child has the mark now */
static void fence_started(struct uproc *parent, int pid);
static void fence_drop(struct uproc *up);                     /* up_free */
static void fence_vfork(int pid, uint64_t *w);                /* ux_clone: woken, and the child has started nothing yet */
static long fence_write(struct uthread *t, int fd, vfs_file *vf, const char *kb, uint64_t n, int64_t off);   /* do_write1: NEED_CPU0 go on */
static char *fence_who(int fd);                               /* the name fd was opened with; with p_file(fd), and before anything waits */
static int  fence_still(struct fence *f, vfs_file *vf, char *who);     /* 1: what was just read through it is its file's, not a newer file's */
static int  fence_maps(struct uthread *t, int fd, vfs_file *vf, struct vfile *v);  /* mmap: v's pages are about to be mapped; 0 or -errno */
static int  fence_shares(struct vfile *v);                    /* 0: the one who asks is fenced, and v is an ordinary program's: it gets pages of its own */
static int  fence_vouch(struct vfile *v);                     /* 0: a fenced program has it mapped, and its file is gone */
static void fence_forget(struct fence *f, struct vfile *v);   /* v is about to be freed */
static int  fence_loaded(vfs_file *vf, const char *path);     /* elf_load: 0: another file has its place */
static long fence_fdattr(const char *path);                   /* fd_attr: 0 or the error */
static long fence_connecting(struct usock *s);                /* net_stream_connect: wait for the task that connects */
static int  fence_addr(struct uthread *t, struct usock *s, const struct saddr *a, int bind, long how);
static int  fence_apart(struct usock *s, struct usock *l);    /* mem_connect: 1 = refuse */
static int  fence_may_pass(struct usock *s, struct pfile **fds, int n);        /* sendmsg with open files */
static int  fence_got_fd(struct usock *s, int fd, int cloexec);                /* recvmsg: an open file came in */
static int  fence_memfd(struct memfd *m, uint64_t size);      /* mf_resize */
static void fence_memfd_gone(struct memfd *m);
static int  fence_owner(void);                                /* us_new: whose socket */
static int  fence_crowd(struct epoll *ep, struct pfile *f);   /* epoll_ctl: 1 = not one more */
static int  fence_timer(int fenced);                          /* tfd_update: 1 = it may have one of the core's timers */
static void fence_timer_back(int fenced);
static long fence_look(struct fence *f, int fd);              /* stat of /dev/fd/N: is it still that file? 0 or -errno */
static int  fence_reopen(int fd, int flags);                  /* ux_fd_reopen: 1 = it asks for more than fd N may */
static void fence_fault(struct uthread *t, int sig, uint64_t addr);    /* the log lines of a crash, of an end by a signal */
static void fence_ends(struct uthread *t, int wstatus);
static int  own_guard(const char *abs, int last, int folders); /* 1 = the kernel's list of the owner's own files: no program writes there */
static void fence_hold(void);                                 /* linux.ko goes, another version comes: nothing fenced moves */
static void fence_back(struct module *self);                  /* that version, before anything else: they go on, or they end */

#endif
