/* kdbhook.c -- the core's side of the kernel debugger (kdbhook.h; the debugger is the add-on kgdb.ko,
 * kernel/addons/debug/).
 *
 * Small on purpose and harmless without the add-on: fault_report asks kdb_trap first about every ring-0 #DB and
 * #BP.  With no add-on and no breakpoint in kdb_bps[] the answer is 0 and the fault goes the old way, as before
 * this file.  Everything here is new names, so a live patch brings it to a running core. */
#include "kdbhook.h"
#include "klib.h"
#include "debug.h"
#include "debug_int.h"     /* debug_panic_cpu */
#include "module.h"
#include "task.h"
#include "clock.h"

struct kdb_bp kdb_bps[KDB_MAX_BP];
static const struct kdb_ops *volatile ops;
static struct module *volatile owner;
static int hooked;

/* breakpoints put back a moment ago: a CPU that still saw the 0xCC traps once more on it, and runs the
 * instruction again instead (the add-on keeps its own list too; this one is for when it is not there) */
#define KDB_RECENT 16
static struct { uint64_t addr, ms; } recent[KDB_RECENT];
static unsigned recent_n;

static void serialise(void)
{
    uint32_t a = 0, b, c = 0, d;
    __asm__ volatile ("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d) : : "memory");
}

static int kdb_live(void)
{
    struct module *m = owner;
    return ops && m && mod_alive(m);
}

int kdb_bp_restore(int i)
{
    if (i < 0 || i >= KDB_MAX_BP) return 0;
    struct kdb_bp *b = &kdb_bps[i];
    int st = b->state, was = 0;
    if (st == KDB_BP_FREE) return 0;
    volatile uint8_t *p = (volatile uint8_t *)(uintptr_t)b->addr;
    if (st == KDB_BP_ARMED && *p == 0xCC) {   /* anything else there: someone else wrote it since (a live patch) */
        *p = b->orig;
        was = 1;
    }
    serialise();
    unsigned k = __atomic_fetch_add(&recent_n, 1, __ATOMIC_RELAXED) % KDB_RECENT;
    recent[k].addr = b->addr;
    recent[k].ms = clock_ms();
    __atomic_store_n(&b->state, (uint8_t)KDB_BP_FREE, __ATOMIC_RELEASE);
    return was;
}

static void restore_all(struct module *m, int all)
{
    for (int i = 0; i < KDB_MAX_BP; i++)
        if (kdb_bps[i].state != KDB_BP_FREE && (all || kdb_bps[i].mod == m)) kdb_bp_restore(i);
}

/* an add-on goes (unload, reload, crash), before its memory is freed: the breakpoints in its code go first; when it
 * is the debugger itself, all of them */
static void gone(struct module *m, int handover)
{
    (void)handover;
    if (m && m == owner) {
        ops = 0;
        owner = 0;
        restore_all(0, 1);
        klog(KLOG_INFO, "kdb: the kernel debugger went; every breakpoint is out of the code");
        return;
    }
    restore_all(m, 0);
}

int kdb_provide(const struct kdb_ops *o, struct module *m)
{
    if (o && (o->version != KDB_VERSION || o->size < sizeof *o)) return -EINVAL;
    if (o && owner && owner != m && mod_alive(owner)) return -EBUSY;
    if (!hooked) hooked = mod_on_gone(gone) == 0;
    if (!o) {
        if (!m || m == owner) {
            ops = 0;
            owner = 0;
            restore_all(0, 1);
        }
        return 0;
    }
    owner = m;
    __atomic_store_n(&ops, o, __ATOMIC_RELEASE);
    return 0;
}

static int recently_restored(uint64_t a)
{
    uint64_t now = clock_ms();
    for (int i = 0; i < KDB_RECENT; i++)
        if (recent[i].addr == a && now - recent[i].ms < 2000) return 1;
    return 0;
}

/* without the add-on: what of this trap is the debugger's left-overs */
static int fallback(struct dbg_regs *r)
{
    if (r->vec == 3) {
        for (int i = 0; i < KDB_MAX_BP; i++) {
            struct kdb_bp *b = &kdb_bps[i];
            if (b->state == KDB_BP_FREE || (b->addr != r->rip - 1 && b->addr != r->rip)) continue;
            uint64_t a = b->addr;
            kdb_bp_restore(i);
            r->rip = a;
            return 1;
        }
        uint64_t a = r->rip - 1;
        if (*(volatile uint8_t *)(uintptr_t)a != 0xCC && recently_restored(a)) {
            r->rip = a;
            return 1;
        }
        return 0;
    }
    if (r->vec == 1) {
        uint64_t dr6;
        __asm__ volatile ("mov %%db6, %0" : "=r"(dr6));
        if ((dr6 & 0x4000) && (r->rflags & 0x100)) {      /* BS: a single step nobody claims any more */
            r->rflags &= ~(uint64_t)0x100;
            dr6 = 0xFFFF0FF0ull;
            __asm__ volatile ("mov %0, %%db6" : : "r"(dr6));
            return 1;
        }
    }
    return 0;
}

int kdb_trap(struct dbg_regs *r)
{
    if (r->cs & 3) return 0;
    const struct kdb_ops *o = __atomic_load_n(&ops, __ATOMIC_ACQUIRE);
    struct module *m = owner;
    if (o && m && debug_panic_cpu < 0 && mod_alive(m)) {
        long rc = mod_call(m, (const void *)(uintptr_t)o->trap, (long)(uintptr_t)r, 0, 0, 0);
        if (rc == 1) return 1;
        if (rc == 0) return 0;
        /* the add-on failed here (-EFAULT: it crashed and is going): what is left is the core's */
    }
    return fallback(r);
}

static int go_cond(void *a)
{
    return *(volatile int *)a || !kdb_live();
}

int kdb_park(volatile int *go)
{
    for (;;) {
        if (*go) return 0;
        if (!kdb_live()) return -ENODEV;
        int rc = task_wait_until(go_cond, (void *)go, 0);
        if (*go) return 0;
        if (rc == -EINTR || rc == -EAGAIN) return rc;
    }
}
