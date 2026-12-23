/* livepatch.h -- live patches of the running core
 * (modular contract 5.4).  A `.dvlp` file (made by dvpatch, user/build/dvpatch.h)
 * replaces changed core functions while everything keeps running: the
 * patch is linked against the running core's symbols (ksyms v2), every CPU
 * stops at a safe point for well under a millisecond, and the first 5 bytes
 * of each old function become a jump to its new body.  Only the newest patch
 * can be reverted.
 *
 * Markers (contract 5.8):
 *   livepatch: applied r<from> -> r<to> funcs <n> pause <us> us
 *   livepatch: deferred r<to> (busy: <function>)
 *   livepatch: FAILED r<to>: <reason>
 *   livepatch: reverted r<to> -> r<from> funcs <n> pause <us> us
 *   core: running r<N> (base r<B> patches <k>)       after every boot and patch
 *
 * the `livepatch` command, kloop_step (task.c) and debug_nmi (debug.c). */
#ifndef LIVEPATCH_H
#define LIVEPATCH_H
#include <stdint.h>
#include <stddef.h>

/* DV_NOPATCH(fn): fn is on some stack at all times, or is the patcher
 * itself: dvpatch refuses a release that changes it (a restart is needed).
 * DV_NOPATCH_FILE: every function of this file.  At file scope, after fn.
 * The names go to .note.dvnopatch, which both linkers drop from the image. */
#define DV_NOPATCH(fn) static const char dv_nopatch_##fn[] __attribute__((section(".note.dvnopatch"), used)) = #fn
#define DV_NOPATCH_FILE static const char dv_nopatch_file_[] __attribute__((section(".note.dvnopatch"), used)) = "*"

/* the .dvlp info section (contract 5.4) */
#define DVLP_MAGIC 0x504C5644u                  /* "DVLP" */
struct dvlp_func {
    const char *name;                           /* "net_poll", or "net_ip.c:arp_age" for a static */
    uint64_t old_addr;                          /* its address in the `from` core */
    uint32_t old_size;
    uint8_t  old_hash[16];                      /* SHA-256 of its bytes in `from`, relocated fields zeroed (dvpatch.h) */
    void    *new_fn;                            /* the replacement, in this object */
};
struct dvlp_info {
    uint32_t magic;                             /* DVLP_MAGIC */
    uint16_t info_version;                      /* 1 */
    uint16_t flags;
    char     from_rel[12], to_rel[12];          /* "r141", "r142": effective core before and after */
    char     kabi[24];                          /* KABI_HASH, NUL-padded; "" = not checked */
    uint32_t nfuncs;
    const struct dvlp_func *funcs;
    int  (*pre)(void);                          /* optional, before the CPUs stop; nonzero = do not apply */
    void (*post)(void);                         /* optional, after they resume */
};

/* At boot, after vfs_init: reads the base release (core= in
 * /etc/devios-release, else r0), registers the `livepatch` command and
 * logs "core: running ...". */
void livepatch_init(void);

/* Apply a patch file (in a task, never on task 0).  trusted: the caller
 * checked it against a signed manifest (the package manager); otherwise only
 * with livepatch.unsigned=1 on the command line.  0 applied, 1 deferred
 * (busy for 10 s; retried every 60 s in the background), < 0 failed; why
 * gets the reason. */
int livepatch_apply(const uint8_t *file, size_t len, int trusted, char *why, size_t cap);
int livepatch_apply_path(const char *path, int trusted, char *why, size_t cap);
/* Revert the newest patch (in a task).  0, or < 0 with why. */
int livepatch_revert(char *why, size_t cap);

/* The effective core ("r142") and the base build's release ("r141"). */
const char *livepatch_effective(void);
void livepatch_set_base(const char *rel);   /* pkg_init: the core this boot runs (no patches yet) */
const char *livepatch_base(void);
int livepatch_count(void);

/* kloop_step (task 0, between main-loop passes): the stop-the-world step
 * when a patch is waiting.  debug_nmi: 1 when the NMI was the patcher's
 * stop request (the CPU was held, now resumed). */
void livepatch_step(void);
struct dbg_regs;
int livepatch_nmi(struct dbg_regs *r);

/* lptest.c: the live-patch tests' probe (its `lptest` command; the private
 * system call 0x4C50, linux.c) */
void lptest_init(void);
long lptest_syscall(long x);
#define LPTEST_SYSCALL 0x4C50

/* task.c: the kernel stacks of every task but the running one, [lo, hi),
 * from each task's saved stack pointer to its stack top.  The count. */
int task_stack_ranges(uint64_t *lo, uint64_t *hi, int max);

#endif
