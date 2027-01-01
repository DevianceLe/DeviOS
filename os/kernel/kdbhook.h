/* kdbhook.h -- the core's side of the kernel debugger (kgdb.ko, kernel/addons/debug/).
 *
 * The debugger is an add-on that is not loaded by default.  The core keeps only this:
 *  - kdb_trap(): fault_report (kern.c) hands it every ring-0 #DB (vector 1) and #BP (vector 3) first.  With the
 *    add-on it goes there (a guarded call: a crash in it ends that call, not the system).  Without it, a breakpoint
 *    still standing in kdb_bps[] (the add-on went, or a panic is on) is put back and its instruction runs again, and
 *    a single step that nobody claims has its trap flag taken off.  Anything else is not the debugger's: 0, and the
 *    fault goes the old way.
 *  - kdb_bps[]: the breakpoints the add-on wrote into code, with the byte each one covers.  They are the core's so
 *    that a breakpoint never outlives the add-on: when it goes (unload, crash) every byte is put back, and when
 *    another add-on goes, the breakpoints in its code are put back before its memory is freed.
 *  - kdb_park(): the add-on stops the task that hit a breakpoint here.  The task blocks like any task that waits
 *    (its CPU and the kernel's lock go to other work) until the add-on lets it go, the add-on goes, or the task is
 *    asked to stop.
 *  - task_dbg() (task.c): what the debugger may know of a task.
 *
 * Nothing here is in KABI_HASH (kexports.c does not include this header): the exports are kexports_add.c's, so a
 * live patch brings all of it to a running core.  Provider: kgdb.  Users: kern.c, task.c, kgdb.ko. */
#ifndef KDBHOOK_H
#define KDBHOOK_H
#include <stdint.h>
#include <stddef.h>

struct dbg_regs;
struct module;

#define KDB_VERSION   1
#define KDB_MAX_BP    64

/* the add-on's side: trap() answers 1 (handled: the frame was changed as needed and fault_common irets), 0 (not
 * the debugger's).  It is called with the CPU's frame; it may block the task (kdb_park). */
struct kdb_ops {
    uint32_t version;                    /* KDB_VERSION */
    uint32_t size;                       /* sizeof(struct kdb_ops) */
    long (*trap)(struct dbg_regs *r);
};

/* one breakpoint: written by the add-on, read by the core when the add-on is not there */
#define KDB_BP_FREE   0
#define KDB_BP_ARMED  1                  /* 0xCC stands at addr, orig is the byte it covers */
#define KDB_BP_LIFTED 2                  /* orig stands at addr for a moment (a step over it); 0xCC comes back */
struct kdb_bp {
    uint64_t addr;
    struct module *mod;                  /* whose code it is in; 0: the core's */
    volatile uint8_t state;              /* KDB_BP_* */
    uint8_t orig;
    uint8_t pad[6];
};
extern struct kdb_bp kdb_bps[KDB_MAX_BP];

/* the add-on registers itself (ops 0: it goes).  0, -EINVAL (another version), -EBUSY (another owner). */
int  kdb_provide(const struct kdb_ops *ops, struct module *owner);
/* kern.c's fault_report, vectors 1 and 3 from ring 0: 1 handled, 0 not the debugger's */
int  kdb_trap(struct dbg_regs *r);
/* block the calling task until *go is nonzero: 0; -ENODEV the add-on went; -EINTR the task was asked to stop;
 * -EAGAIN where nothing may block (the main loop, a CPU's own work, a panic) */
int  kdb_park(volatile int *go);
/* put a breakpoint's byte back now (the add-on's own removal, and the core's): 1 it was there, 0 not */
int  kdb_bp_restore(int i);

/* task.c: what the debugger may know of a task */
struct task_dbg {
    int tid;
    char state;                          /* 'R' ready/running, 'S' blocked, 'Z' ended */
    char self;                           /* 1: the calling task */
    char running;                        /* 1: a CPU runs it now (its registers are not saved anywhere) */
    char movable;
    int io_depth;                        /* brackets held in the disk layer (task_io_enter): it holds a disk lock */
    int pad;
    uint64_t rsp;                        /* where its switch saved r15 r14 r13 r12 rbx rbp rflags rip; 0 if running */
    uint64_t stack_lo, stack_hi;         /* its stack */
};
int  task_dbg(int tid, struct task_dbg *d);   /* 0, or -ESRCH */

#endif
