/* livepatch.h -- live patches: changed functions of the running kernel and of its loaded add-ons are replaced while
 * everything keeps running.
 *
 * A `.dvlp` file (made by dvpatch, user/build/dvpatch.h) holds the changed functions and what they need.  It is
 * linked against the running code, every CPU stops at a safe point for well under a millisecond, and the first
 * 5 bytes of each old function become a jump to its new body.  Only the newest patch of the core, and the newest
 * one of each add-on, can be taken back out.
 *
 * THE PATCHER IS AN ADD-ON (livepatch.c, livepatch.ko), so it can be updated like any other.  The core keeps
 * lphook.c: the names below that the rest calls, the release this core was started as, the list of patches (a new
 * version of the patcher takes it over), the memory patches brought in with the names of its functions (crash
 * reports, module.c), the main loop's stop and the hold of a CPU that only an NMI reaches.  Without the add-on every
 * call answers -ENODEV: updates of the core wait for a restart, nothing else changes.
 *
 * Markers:
 *   livepatch: applied r<from> -> r<to> funcs <n> pause <us> us          the core
 *   livepatch: applied <add-on> <from> -> <to> funcs <n> pause <us> us   an add-on, by its file's SHA-256 (8 digits)
 *   livepatch: deferred <to> (busy: <function>)
 *   livepatch: FAILED <to>: <reason>
 *   livepatch: reverted <to> -> <from> funcs <n> pause <us> us
 *   core: running r<N> (base r<B> patches <k>)       after every boot and patch
 *
 * docs/core-swap.md says how to write code that can be patched, and what to do for a changed initial
 * value (DV_NEWVAL, DV_ATPATCH below). */
#ifndef LIVEPATCH_H
#define LIVEPATCH_H
#include <stdint.h>
#include <stddef.h>
struct module;
struct dbg_regs;

/* ------------------------------------------------------------ in the sources
 * DV_NOPATCH(fn): fn is on some stack at all times, or is part of the stop itself: dvpatch refuses a release that
 * changes it (a restart is needed), except with DV_INUSE_OK below.  Keep such a function tiny: a frame that calls a
 * noinline body, which can be patched.  DV_NOPATCH_FILE: every function of this file.  At file scope, after fn.
 * The names go to .note.dvnopatch, which is not in the image. */
#define DV_NOPATCH(fn) static const char dv_nopatch_##fn[] __attribute__((section(".note.dvnopatch"), used)) = #fn
#define DV_NOPATCH_FILE static const char dv_nopatch_file_[] __attribute__((section(".note.dvnopatch"), used)) = "*"

/* DV_NEWVAL(var): var (a variable at file scope) got another initial value, and the running system is to get it too:
 * a live patch writes it over var while all CPUs stand still.  Without this line a changed initial value refuses the
 * patch, because the running value may have moved on: only for what nothing but the source sets (a limit, a table).
 *
 * DV_ATPATCH(var) { ... }: the same, but this code runs at the stop instead: it brings the running var to what the
 * new code expects (var's size must be the same).  No waiting, no allocating, no printing, short; it may call
 * anything that keeps to that.  Such a patch cannot be taken back out.
 *
 * Both count only for the release in which var's initial value differs from the one before; the lines may stay
 * or go afterwards.  The code of DV_ATPATCH is not in the image, only in the patch. */
#define DV_NEWVAL(var) static const char dv_newval_##var[] __attribute__((section(".note.dvnewval"), used)) = #var
#define DV_ATPATCH(var) \
    static __attribute__((section(".dvatpatch." #var), used, noinline)) void dv_atpatch_##var(void)

/* DV_INUSE_OK(fn, "r189: only the log line"): fn is nearly always in use somewhere (vfs_read: a program that waits for
 * its next line; a function with DV_NOPATCH), and this change of it may go in all the same: the calls that run now end
 * in the old code, and new calls take the new.  Say what the change is: the line counts for this one change only (a
 * release whose from has the very same line does not know it).  Not when old and new code must not run side by side:
 * another order of locks, another meaning of a field.  A loop that never ends stays the old one until the restart. */
#define DV_INUSE_OK(fn, words) static const char dv_inuse_##fn[] __attribute__((section(".note.dvinuse"), used)) = #fn "\t" words

/* DV_LAYOUT_OK("struct task: x is new"): the release tool refuses a patch when a struct, union, variable type or enum
 * value of the running data changed its form, and says which (lpmake.py).  When such a change is harmless (nothing in
 * memory has the old form, or the new code can take it), this line with exactly the words it printed accepts that one
 * change. */
#define DV_LAYOUT_OK(words) _Static_assert(sizeof(words) > 1, "say what changed")

/* ------------------------------------------------------------ the .dvlp info section */
#define DVLP_MAGIC 0x504C5644u                  /* "DVLP" */
#define DVLP_F_START 1                          /* flags: it changes code that runs when the add-on starts */
#define DVLP_FN_INUSE 1                         /* a function's flags: its old body may still be in use (DV_INUSE_OK) */
struct dvlp_func {
    const char *name;                           /* "net_poll", or "net_ip.c:arp_age" for a static */
    uint64_t old_addr;                          /* its address in the `from` core; 0 in an add-on's patch */
    uint32_t old_size;
    uint8_t  old_hash[16];                      /* SHA-256 of its bytes in `from`, relocated fields zeroed (dvpatch.h) */
    uint32_t flags;
    void    *new_fn;                            /* the replacement, in this object */
};
struct dvlp_val {                               /* with[size] is written to at; size 0: only a name for later patches */
    void       *at;
    const void *with;
    uint32_t    size, pad;
    const char *name;
};
struct dvlp_info {
    uint32_t magic;                             /* DVLP_MAGIC */
    uint16_t info_version;                      /* 1; 2: with the fields at the end (a patcher that does not know them refuses) */
    uint16_t flags;
    char     from_rel[12], to_rel[12];          /* "r141", "r142": effective core before and after; "mod" for an add-on */
    char     kabi[24];                          /* KABI_HASH, NUL-padded; "" = not checked */
    uint32_t nfuncs;
    const struct dvlp_func *funcs;
    int  (*pre)(void);                          /* optional, before the CPUs stop; nonzero = do not apply */
    void (*post)(void);                         /* optional, after they resume */
    /* info_version 2 */
    uint32_t nvals, nruns;
    const struct dvlp_val *vals;
    void (*const *runs)(void);                  /* DV_ATPATCH: called at the stop, after vals */
    char     mod[24];                           /* the add-on it is for, "" the core */
    uint8_t  from_sha[32], to_sha[32];          /* the add-on's file before and after */
};
#define DVLP_INFO1 88                           /* bytes of version 1 */

/* ------------------------------------------------------------ for the rest of the kernel (lphook.c) */
/* Apply a patch file (in a task, never on task 0).  how: LP_TRUSTED: the caller checked it against a signed manifest
 * (the updater); without it only with livepatch.unsigned=1 on the command line.  0 applied, 1 deferred (a function was
 * busy for 10 s: tried again in the background until it goes in), < 0 failed; why gets the reason.
 * An add-on's patch that changes code which only runs when the add-on starts: -EXDEV, a reload does more; LP_FORCE
 * applies it all the same (the add-on cannot go now).  LP_NOWAIT: -EBUSY instead of deferred. */
#define LP_TRUSTED 1
#define LP_FORCE   2
#define LP_NOWAIT  4
int livepatch_apply_path(const char *path, int how, char *why, size_t cap);
/* The effective core ("r142"), the release this core was started as ("r141"), how many patches it has on top. */
const char *livepatch_effective(void);
const char *livepatch_base(void);
int  livepatch_count(void);
/* The updater: the release whose core runs.  With patches on top: the last one reached this release (one that only
 * changed other things keeps the core's code, but not its name). */
void livepatch_set_base(const char *rel);

void livepatch_step(void);                      /* kloop_step, between two passes: a waiting patch's stop */
int  livepatch_nmi(struct dbg_regs *r);         /* debug_nmi: 1 when the NMI was the patcher's (the CPU was held) */

/* ------------------------------------------------------------ the memory patches brought in: kept by the core */
struct lp_sym  { uint32_t off, size; const char *name; };
struct lp_code {
    struct lp_code *next;
    uint64_t lo, hi;                            /* one dma_alloc block below 2 GiB */
    struct module *mod;                         /* whose functions these are, 0: the core's */
    struct lp_sym *sym;                         /* its functions; the names stand behind the array (one kmalloc block) */
    int nsym;
};
void livepatch_code_add(struct lp_code *c);     /* all of it is the core's from then on */
void livepatch_code_del(struct lp_code *c);     /* out of the list, and freed */
void livepatch_module_gone(struct module *m);   /* module.c: the add-on's memory goes, and its patches' with it */
const struct lp_code *livepatch_code_at(uint64_t addr);
/* ksyms.c: the function of a patch that holds addr (0: none), and "e1000:e_rx(patch)+0x12/0x80" (0: not in a patch) */
const char *livepatch_code_name(uint64_t addr, uint64_t *off, uint32_t *size);
int  livepatch_format(uint64_t addr, char *buf, size_t cap);

/* ------------------------------------------------------------ the patcher's end */
struct livepatch_ops {
    int (*apply_path)(const char *path, int how, char *why, size_t cap);
    void (*renamed)(const char *rel);           /* livepatch_set_base with patches on top */
};
#define LP_CPUS 32                              /* SMP_MAX_CPUS */
struct livepatch_core {
    char base[12];                              /* "": not known, "r0" for others */
    char eff[12];                               /* the newest core patch's release, "" without one */
    int  npatch;                                /* core patches on top */
    void *state;                                /* the patcher's list */
    void (*volatile run)(void *);               /* the main loop calls it between two passes, then clears it */
    void *arg;
    /* the hold: an NMI takes a CPU that is busy with a long job out of it until nmi_go.  In the core, so that a late
     * one never finds the patcher gone. */
    volatile int nmi_go;
    volatile int nmi_want[LP_CPUS], nmi_parked[LP_CPUS];
    volatile uint64_t nmi_rip[LP_CPUS], nmi_rsp[LP_CPUS], nmi_cs[LP_CPUS];
};
extern struct livepatch_core livepatch_core;
void livepatch_provide(const struct livepatch_ops *ops, struct module *owner);     /* 0: it goes */
/* the updater's end (devupd.c): the core's patches changed; it keeps them in state.json (core.patches) */
int pkg_state_core(const char *base, const char *effective, const char *patches_json);

/* module.c: what the patcher needs of a loaded add-on */
struct mod_patch_info {
    const uint8_t *file;                        /* the .ko its image was linked from */
    size_t len;
    uint64_t lo, hi;                            /* its image */
    uint32_t instance;
    int live;                                   /* MOD_F_LIVE: it has its own way to be replaced while it runs */
};
int  mod_patch_info(struct module *m, struct mod_patch_info *i);       /* 0, or -ENODEV: not running */
const void *mod_patch_import(struct module *m, const char *name);      /* an export m may use without a new dependency */
/* where the sections of a .ko lie in its image, NO_OFF ~0ull for those not loaded; the image's size, 0: a bad file */
uint64_t mod_sec_layout(const uint8_t *file, size_t len, uint64_t *off, int nsh);
int  mod_op_begin(struct module *who, char *msg, int cap);     /* one load, unload, reload or patch at a time */
void mod_op_end(void);                          /* also when `who` crashes */

/* task.c: the kernel stacks of every task but the running one, [lo, hi), from each task's saved stack pointer to its
 * stack top.  The count. */
int task_stack_ranges(uint64_t *lo, uint64_t *hi, int max);

/* lptest.c: what the live-patch tests replace (their load is lptest_cmd.c, the selftest add-on; the private system
 * call 0x4C50, linux.c) */
long lptest_syscall(long x);
#define LPTEST_SYSCALL 0x4C50

#endif
