/* linux.c -- Linux x86-64 programs.  Threads and their kernel
 * halves (K tasks), the system call dispatcher, processes (clone, execve,
 * wait4, exit), signals, futexes, time, memory calls.  Files and terminals
 * are in linux_fs.c.  See uproc.h for the model.
 *
 * A thread's K task runs ux_thread_loop on CPU 0: it runs the thread's user
 * code inline (run_user) or, when APs take program threads, waits while the
 * thread runs there; every trap that needs the kernel comes back to K, which
 * handles it with the ordinary kernel API (blocking like any task).  Signals
 * are acted on in K right before the thread goes back to user mode. */
#include "uproc.h"
#include "linux_int.h"
#include "proc.h"
#include "r3apps.h"
#include "vfs.h"
#include "debug.h"
#include "clock.h"
#include "tls.h"
#include "mem.h"
#include "io.h"
#include "smp.h"
#include "kobj.h"
#include "ux_int.h"
#include "livepatch.h"     /* the live-patch probe syscall */
void power_request(int reboot);   /* power.c (net.h): reboot(2) */

#define NEED NEED_CPU0

#define CLONE_VM             0x100
#define CLONE_SIGHAND        0x800
#define CLONE_VFORK          0x4000
#define CLONE_THREAD         0x10000
#define CLONE_SETTLS         0x80000
#define CLONE_PARENT_SETTID  0x100000
#define CLONE_CHILD_CLEARTID 0x200000
#define CLONE_CHILD_SETTID   0x1000000

#define SA_ONSTACK   0x08000000ull
#define SA_RESTART   0x10000000ull
#define VM_ANONSHARE 0x01000000u                /* vma.flags, ours alone: MAP_SHARED | MAP_ANONYMOUS (fork_share) */
#define SA_NODEFER   0x40000000ull
#define SA_RESETHAND 0x80000000ull
#define SS_ONSTACK   1
#define SS_DISABLE   2
#define FRAME_SIZE   440
#define SIGB(s)      (1ull << ((s) - 1))
#define UNBLOCKABLE  (SIGB(SIGKILL) | SIGB(SIGSTOP))
#define SIGBUS       7
#define SIGWINCH     28
#define SIGURG       23

#define MAP_SHARED     0x01
#define MAP_FIXED      0x10
#define MAP_ANONYMOUS  0x20
#define MAP_FIXED_NOREPLACE 0x100000

static struct uproc *ux_all;
static uint8_t nosys_seen[64];

/* -------------------------------------------------------------- helpers */
static void put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }
static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static uint64_t get64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

static int tee_on = -1;
void ux_tee(int fd, const char *buf, size_t n)
{
    if (tee_on < 0) tee_on = kcmdline_has("proc.tee") ? 1 : 0;
    if (!tee_on || (fd != 1 && fd != 2)) return;
    for (size_t i = 0; i < n; i++) dbg_putc(buf[i]);
}

/* the vDSO.  Page 0 is vvar (read-only to programs), page 1 the
 * ELF image (tools/vdso.asm -> vdso_img.h); every Linux program gets both
 * (VM_SHARED, the same frames) and AT_SYSINFO_EHDR.  vdso_publish writes
 * vvar under a sequence count (odd while writing), one writer at a time
 * (vv_lock, trylock: a busy writer means a fresh copy is on its way). */
#include "vdso_img.h"
static volatile int ptr_n;                   /* ux_ptrace.c: threads traced (0: none, every hook is this one look) */
static void ptr_cut(struct uthread *t, long nr);    /* ux_ptrace.c: a parked wait of a traced thread cut short (any CPU) */
static void ptr_sleep_end(struct uthread *t, uint64_t end, uint64_t urem);  /* ux_ptrace.c: where a cut-short sleep was to end */
static long ptr_restart_sleep(struct uthread *t);   /* ux_ptrace.c: restart_syscall (219) */
static uint8_t vdso_pages[2][4096] __attribute__((aligned(4096)));
struct vvar { volatile uint32_t seq, ok; volatile uint64_t tsc0, mult; volatile int64_t rt_off; };
static kspinlock vv_lock = KSPINLOCK_INIT;
static int vdso_on = -1;
/* The page with the image programs get now.  A new linux.ko takes the variables of the running one over, and what was mapped before is
 * mapped (and run) by the programs that live: another image gets another page, and the old one stays.  vdso_pages[1] was the first. */
static uint8_t *vdso_code;

static int64_t rt_off;
uint64_t ux_real_ns(void);
static void vdso_publish(void)
{
    if (vdso_on <= 0 || !kspin_trylock(&vv_lock)) return;
    struct vvar *v = (struct vvar *)(void *)vdso_pages[0];
    uint64_t t0, m;
    clock_tsc_params(&t0, &m);
    v->seq++;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    v->tsc0 = t0;
    v->mult = m;
    v->rt_off = rt_off;
    v->ok = m != 0;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    v->seq++;
    kspin_unlock(&vv_lock);
}

uint64_t ux_vdso_map(struct mm *mm)
{
    if (vdso_on < 0) {
        vdso_on = kcmdline_int("linux.vdso", 1) != 0;
        if (vdso_on) {
            (void)ux_real_ns();                 /* sets rt_off */
            vdso_publish();
        }
    }
    if (!vdso_on) return 0;
    uint8_t *code = __atomic_load_n(&vdso_code, __ATOMIC_ACQUIRE);
    if (!code || memcmp(code, vdso_img, sizeof vdso_img)) {
        code = (uint8_t *)(uintptr_t)pm_alloc(0, 1);
        if (!code) return 0;
        memcpy(code, vdso_img, sizeof vdso_img);
        __atomic_store_n(&vdso_code, code, __ATOMIC_RELEASE);
    }
    uint64_t a = mm_find_free(mm, 2 * PAGE_SIZE, STACK_TOP - STACK_SIZE - (1ull << 20));
    if (!a) return 0;
    uint64_t pages[2] = { (uint64_t)(uintptr_t)vdso_pages[0], (uint64_t)(uintptr_t)code };
    if (mm_map(mm, a, 2 * PAGE_SIZE, PROT_READ | PROT_EXEC, VM_SHARED)) return 0;
    if (mm_insert_pages(mm, a, pages, 2, PROT_READ | PROT_EXEC, 0)) { mm_unmap(mm, a, 2 * PAGE_SIZE); return 0; }
    return a + PAGE_SIZE;
}

uint64_t ux_real_ns(void)
{
    uint64_t m = clock_ns();
    int64_t off = (int64_t)clock_time_ms() * 1000000 - (int64_t)m;
    if (!rt_off || off > rt_off + 2000000 || off < rt_off - 2000000) {
        rt_off = off;
        vdso_publish();                         /* the vDSO's realtime follows */
    }
    return m + (uint64_t)rt_off;
}

/* -------------------------------------------------------------- threads */
static struct uthread *ut_new(struct uproc *up, struct proc *p)
{
    struct uthread *t = kzalloc(sizeof *t);
    if (!t) return 0;
    t->fpu_mem = kzalloc(fpu_area_size() + 64);
    if (!t->fpu_mem) { kmfree(t); return 0; }
    t->fpu = (uint8_t *)(((uintptr_t)t->fpu_mem + 63) & ~(uintptr_t)63);
    t->fpu_cpu = -1;
    fpu_init_thread(t);
    t->up = up;
    t->p = p;
    t->where = T_CPU0;
    t->pending = -1;
    t->restart_nr = -1;
    t->ss_flags = SS_DISABLE;
    t->start_us = clock_us();
    t->next = up->threads;
    up->threads = t;
    up->nthreads++;
    return t;
}

static void ut_unlink(struct uthread *t)
{
    struct uproc *up = t->up;
    for (struct uthread **pp = &up->threads; *pp; pp = &(*pp)->next)
        if (*pp == t) { *pp = t->next; up->nthreads--; break; }
}

static void ut_free(struct uthread *t)
{
    fence_used(t);
    int n = smp_cpus();
    for (int c = 0; c < n; c++) {
        struct uthread *exp = t;
        __atomic_compare_exchange_n(&percpu[c].fpu_owner, &exp, (struct uthread *)0, 0,
                                    __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    }
    kmfree(t->fpu_mem);
    kmfree(t);
}

static struct uproc *up_new(struct proc *p)
{
    struct uproc *up = kzalloc(sizeof *up);
    if (!up) return 0;
    up->p = p;
    up->next_all = ux_all;
    ux_all = up;
    return up;
}

/* the file each program runs, for /proc/PID/exe and dv-compositor's data-control check.  The core keeps
 * it too (proc.c, p->exe) but shows it to the process itself only.  Written where a program starts (ux_exec_main), at
 * execve and at fork, and gone with its uproc: a pid used again never answers with an old path.  A program that was
 * running before this version of linux.ko came has no entry until it is started again. */
struct upexe { struct upexe *next; struct uproc *up; char path[]; };
static struct upexe *ux_exes;
static const char *exe_of(struct uproc *up)
{
    for (struct upexe *x = ux_exes; x; x = x->next) if (x->up == up) return x->path;
    return 0;
}
static void exe_set(struct uproc *up, const char *path)         /* 0: none.  No memory: none either, never the old one */
{
    size_t n = path ? strlen(path) + 1 : 0;
    struct upexe *x = path ? kmalloc(sizeof *x + n) : 0;
    if (x) memcpy(x->path, path, n);
    for (struct upexe **p = &ux_exes; *p; p = &(*p)->next)
        if ((*p)->up == up) { struct upexe *o = *p; *p = o->next; kmfree(o); break; }
    if (!x) return;
    x->up = up;
    x->next = ux_exes;
    ux_exes = x;
}

/* PR_SET_PDEATHSIG.  prctl said yes and kept nothing, so the signal never came: Electron's relauncher (Discord's
 * restart after its voice watchdog, after an update, app.relaunch()) asks for SIGUSR2 at its parent's end, tells the parent it may go,
 * and waits for that signal on a signalfd.  Kept beside the uproc like exe_set (a linux.ko adopted live must not grow uprocs made
 * before it); a fork's child has none, as on Linux, and execve keeps it.  Sent when a process ends (ux_thread_end), to each Linux child
 * of it that asked. Linux sends it when the thread that made the child ends; here it is the process's end, which is what a waiting
 * helper means.  The core gives the orphans to init just after, so for that moment getppid() can still name the old parent. */
struct updeath { struct updeath *next; const struct uproc *up; int sig; };
static struct updeath *ux_pdeaths;
static int pdeath_of(const struct uproc *up)
{
    for (struct updeath *d = ux_pdeaths; d; d = d->next) if (d->up == up) return d->sig;
    return 0;
}
static int pdeath_set(const struct uproc *up, int sig)          /* 0: none.  -ENOMEM: none either */
{
    for (struct updeath **pp = &ux_pdeaths; *pp; pp = &(*pp)->next)
        if ((*pp)->up == up) {
            struct updeath *o = *pp;
            if (sig) { o->sig = sig; return 0; }
            *pp = o->next;
            kmfree(o);
            return 0;
        }
    if (!sig) return 0;
    struct updeath *d = kmalloc(sizeof *d);
    if (!d) return -ENOMEM;
    d->up = up;
    d->sig = sig;
    d->next = ux_pdeaths;
    ux_pdeaths = d;
    return 0;
}
static void pdeath_send(int parent)                             /* parent ends: its children that asked get their signal */
{
    for (struct updeath *d = ux_pdeaths; d; d = d->next) {
        const struct uproc *u = d->up;
        if (u->p && !u->exiting && d->sig < 32 && proc_ppid(u->p) == parent) proc_kill(proc_pid(u->p), d->sig);
    }
}

static void ln_drop_up(const struct uproc *up);
static void wine_up_gone(const struct uproc *up);
static void plk_up_gone(const struct uproc *up);        /* ux_lock.c */
static void plk_exec(struct uthread *t);
static void up_free(struct uproc *up)
{
    ln_drop_up(up);
    plk_up_gone(up);                                        /* the process's fcntl locks go */
    wine_up_gone(up);                                       /* wine-sync: its personality, its queued signals' info */
    if (up->sa[0].handler) fence_drop(up);
    else cage_drop(up);
    exe_set(up, 0);
    pdeath_set(up, 0);
    for (struct uproc **pp = &ux_all; *pp; pp = &(*pp)->next_all)
        if (*pp == up) { *pp = up->next_all; break; }
    kmfree(up);
}

/* ux_cur, ux_should_stop, ux_blocked_sigs, ux_rss_kb and
 * ux_signal_notify are the core's (uxcore.c): linux.c is the module linux.ko */

/* -------------------------------------------------------------- futexes */
struct fwait {
    struct mm *mm;
    uint64_t uaddr;
    uint32_t bits;
    volatile int woken;
    struct waitq q;
    struct fwait *next;
};
static struct fwait *fw_head;
static kspinlock fw_lock = KSPINLOCK_INIT;

/* a futex word in a shared mapping (MAP_SHARED, memfd) is
 * keyed by its frame, so the processes sharing it meet; every other word by
 * (mm, address), as before.  FUTEX_PRIVATE_FLAG skips the look-up. */
static char fshared_tag;
#define FSHARED ((struct mm *)(void *)&fshared_tag)
int ux_futex_shared_key(struct mm *mm, uint64_t uaddr, uint64_t *key)
{
    kspin_lock(&mm->lock);
    struct vma *v = mm_vma(mm, uaddr);
    int shared = v && ((v->flags & VM_SHARED) || v->file);
    kspin_unlock(&mm->lock);
    if (!shared) return -1;
    uint64_t pa = vm_user_pa(mm, uaddr, 0);
    if (!pa) return -1;
    *key = pa;
    return 0;
}
static void fkey(struct mm *mm, uint64_t uaddr, int priv, struct mm **km, uint64_t *ka)
{
    uint64_t k;
    *km = mm;
    *ka = uaddr;
    if (!priv && !ux_futex_shared_key(mm, uaddr, &k)) { *km = FSHARED; *ka = k; }
}

static struct uthread *pk_head;              /* threads parked on an AP (fw_lock) */
static int fx_read(struct mm *mm, uint64_t uaddr, uint32_t *v);


/* FUTEX_WAIT without CPU 0.  A thread on an AP waiting on a private
 * futex is parked: its FPU state saved, then (under fw_lock, after the value
 * check) put on pk_head; the AP leaves it and runs others.  Whoever takes it
 * off pk_head under fw_lock owns it: a wake (rax 0), the timeout poller
 * (-ETIMEDOUT) or a kick (-EINTR, to CPU 0 for the signal) -- and only then
 * queues it again (sched_enqueue / sched_to_cpu0, outside fw_lock).
 * Lock order: fw_lock, then mm->lock (fx_read) -- never rq_lock inside. */
static void pk_unlink_locked(struct uthread *u)
{
    for (struct uthread **pp = &pk_head; *pp; pp = &(*pp)->pk_next)
        if (*pp == u) { *pp = u->pk_next; break; }
    u->pk_next = 0;
    u->parked = 0;
}

static int pk_should_stop(struct uthread *t)
{
    uint64_t pend = (t->sigpend | (uint64_t)*proc_sigpend_ptr(t->p) >> 1) & ~t->sigmask;
    return pend || t->up->exiting || t->dead;
}

/* bots-lost: a park returns UX_PARKED to the core's AP loop, which then still writes t->pending = -1
 * (uentry.c, ap_run_thread: in sched_ap_run, DV_NOPATCH).  The thread may run on another CPU by then: if that one
 * has just handed it to CPU 0 for a call (pending UV_SYSCALL), the late -1 erases it, CPU 0's K sees "nothing to
 * finish" and lets the program go on past the syscall instruction with rax still the call's number.  recv "returned"
 * 45 bytes it never wrote, sendmsg "sent" 46 it never sent:  Mended here, the core untouched:
 *  - every park sets pending to -1 itself, under fw_lock before the thread is on the list (pk_hold), so a kick that
 *    hands it to CPU 0 at once never finds the vector of the call that parked;
 *  - a call an AP hands to CPU 0 is marked (ux_fast_syscall: restart_nr = nr while rax is nr; a real restart always
 *    has rax -EINTR); ux_syscall_body takes the mark off when CPU 0 does the call, ux_check, which runs instead when
 *    the vector was erased, finds it and puts rip back on the syscall instruction, so that the call runs (pk_lost) */
static uint64_t pk_lost;                     /* /proc/lanes: calls CPU 0 would have skipped, run again */
static int pk_hold(struct uthread *t) { int v = t->pending; t->pending = -1; return v; }

static volatile uint64_t pk_soonest = ~0ull;   /* the earliest parked deadline (fw_lock; read without) */

/* WAITS THAT END IN TIME.  CPU 0 ends them all, and it halts until an interrupt, at the latest the 1 kHz tick: a wait could end up to 1 ms late.  For a
 * limit that comes before the next tick it sets the timer of its own interrupt controller, which the core leaves alone on CPU 0 (on the others it is the
 * programs' time slice).  The vector is the wake-up's, whose handler does nothing.  Threads that are parked are on pk_head; those that wait in the kernel
 * (poll, select, epoll_wait) put a struct due on their stack into due_head (under the kernel's lock) and are woken by it. */
#define TM_NEAR 1100000ull                      /* ns: what is further away waits for a tick to come near */
struct due { struct due *next; uint64_t at; struct waitq *q; };
static struct due *due_head;
static volatile uint64_t due_soonest = ~0ull;
static volatile uint64_t tm_armed;              /* CPU 0's timer fires then (clock_ns); in the past: it is not set */
static volatile uint32_t tm_apic0 = ~0u;        /* CPU 0's number at the interrupt controllers, for the others */
volatile uint32_t *smp_lapic_base(void);
static void tm_arm(uint64_t at)                 /* on CPU 0 */
{
    volatile uint32_t *L = smp_lapic_base();
    uint64_t per10ms = percpu[1].tick_init, now = clock_ns();       /* the same clock for all of them; 0: no other CPU, then the tick has to do */
    if (!L || !per10ms) return;
    tm_apic0 = L[0x20 / 4] >> 24;
    uint64_t f = kirq_save();
    L[0x3E0 / 4] = 0x3;
    L[0x320 / 4] = UV_IPI;                      /* once */
    L[0x380 / 4] = (uint32_t)((at > now ? at - now : 0) * per10ms / 10000000) + 1;
    tm_armed = at > now ? at : now + 1;
    kirq_restore(f);
}
/* a wait ends at `at`: does CPU 0 wake up in time?  Any CPU */
static void tm_need(uint64_t at)
{
    uint64_t now = clock_ns();
    if (!at || at > now + TM_NEAR || (tm_armed > now && tm_armed <= at)) return;
    if (!smp_cpu_index()) { tm_arm(at); return; }
    volatile uint32_t *L = smp_lapic_base();
    if (!L || tm_apic0 == ~0u) return;
    uint64_t f = kirq_save();                   /* the wake-up to CPU 0: its main loop looks (pk_timeouts) and sets its timer */
    while (L[0x300 / 4] & 1u << 12) __asm__ volatile ("pause");
    L[0x310 / 4] = tm_apic0 << 24;
    L[0x300 / 4] = 0x4000u | UV_IPI;
    while (L[0x300 / 4] & 1u << 12) __asm__ volatile ("pause");
    kirq_restore(f);
}
static void due_add(struct due *d, struct waitq *q, uint64_t at)
{
    d->q = q;
    d->at = at;
    d->next = due_head;
    due_head = d;
    if (at < due_soonest) due_soonest = at;
    tm_need(at);
}
static void due_del(struct due *d)
{
    for (struct due **p = &due_head; *p; p = &(*p)->next)
        if (*p == d) { *p = d->next; break; }
}
static void due_wake(uint64_t now)              /* the main loop */
{
    if (now < due_soonest) return;
    uint64_t soon = ~0ull;
    for (struct due *d = due_head; d; d = d->next) {
        if (now >= d->at) { d->at = ~0ull; waitq_wake_all(d->q); }
        else if (d->at < soon) soon = d->at;
    }
    due_soonest = soon;
}
#include "ux_lane.h"                         /* sockets and eventfds without the kernel's lock */

/* wine-sync: futex_waitv (449), see fwv_park below.  A thread parked in it on an AP has its futexes' keys
 * in a slot here (fw_lock): fwv_slots for up to FWV_SMALL futexes, fwv_bigs for more.  Its pk_uaddr is FWV_MARK << 32
 * | the slot, pk_mm and pk_bits 0: no other futex call matches it. */
#define FWV_MAX    128                          /* futex_waitv's limit, as Linux */
#define FWV_SMALL  8
#define FWV_SLOTS  96
#define FWV_BIGS   8
#define FWV_MARK   0x46575657u                  /* pk_uaddr >> 32: parked by fwv_park */
struct fwv_key { struct mm *mm; uint64_t ka; };
struct fwv_slot { struct uthread *t; int n; struct fwv_key k[FWV_SMALL]; };
struct fwv_big { struct uthread *t; int n; struct fwv_key k[FWV_MAX]; };
static struct fwv_slot fwv_slots[FWV_SLOTS];
static struct fwv_big fwv_bigs[FWV_BIGS];
static int fwv_parked;                          /* slots in use (fw_lock) */
static uint64_t fwv_did[5];                     /* /proc/lanes: parked on an AP, waited the old way, woken, timed out, a value differed */
#define FWV_COUNT(i) __atomic_add_fetch(&fwv_did[i], 1, __ATOMIC_RELAXED)
/* fw_lock is held, t leaves the park list: 1 if it was parked by fwv_park (its slot is free again) */
static int fwv_unslot(struct uthread *t)
{
    if ((uint32_t)(t->pk_uaddr >> 32) != FWV_MARK) return 0;
    unsigned i = (unsigned)t->pk_uaddr & 0xFFFF;
    struct uthread **st = i < FWV_SLOTS ? &fwv_slots[i].t : i < FWV_SLOTS + FWV_BIGS ? &fwv_bigs[i - FWV_SLOTS].t : 0;
    t->pk_uaddr = 0;
    if (st && *st == t) { *st = 0; fwv_parked--; }
    return 1;
}

int ux_unpark_kick(struct uthread *t)
{
    __atomic_thread_fence(__ATOMIC_SEQ_CST);     /* the caller stored t->kick (see futex_park) */
    if (!__atomic_load_n(&t->parked, __ATOMIC_ACQUIRE)) return 0;
    kspin_lock(&fw_lock);
    int was = t->parked;
    int sleep = t->pk_sleep;
    if (was && sleep == 2) {                     /* a guest in HLT: it looks itself, KVM_RUN runs again */
        pk_unlink_locked(t);
        ln_unslot(t);
        t->pk_sleep = 0;
        kspin_unlock(&fw_lock);
        if (pk_should_stop(t)) { ln_intr(t); sched_to_cpu0(t); }
        else sched_enqueue(t);
        return 1;
    }
    if (was && sleep && !pk_should_stop(t)) {    /* a sleep goes on past a signal it blocks */
        kspin_unlock(&fw_lock);
        return 1;
    }
    if (was) pk_unlink_locked(t);
    int fv = was && fwv_unslot(t);              /* wine-sync: a futex_waitv */
    kspin_unlock(&fw_lock);
    if (!was) return 0;
    long pnr = (long)t->regs.rax;               /* the call's number still (a park leaves rax alone) */
    t->regs.rax = (uint64_t)-EINTR;
    if (sleep) {                                /* EINTR, not restarted; CPU 0 writes the time left */
        uint64_t now = clock_ns();
        t->pk_rem_ns = t->pk_deadline_ns > now ? t->pk_deadline_ns - now : 0;
        t->pk_sleep = 0;
        if (ptr_n) {                            /* traced: it restarts unless a handler runs (ux_ptrace.c) */
            ptr_cut(t, pnr);
            ptr_sleep_end(t, pnr == 230 && (UARG1(t) & 1) ? 0 : t->pk_deadline_ns, t->pk_rem_uaddr);   /* an absolute one: its own end */
        }
    } else {
        t->restart_nr = fv ? 449 : 202;         /* as the CPU 0 wait: ux_check restarts it if it should */
    }
    sched_to_cpu0(t);
    return 1;
}

/* parked waits whose time is up at now, off the list (fw_lock); pk_run_expired lets them run.  Any CPU */
static struct uthread *pk_expired(uint64_t now, uint64_t late)   /* late: only when the soonest is so much behind */
{
    struct uthread *l = 0;
    uint64_t soon = ~0ull;
    kspin_lock(&fw_lock);
    if (late && (pk_soonest == ~0ull || now < pk_soonest + late)) { kspin_unlock(&fw_lock); return 0; }   /* another CPU did it */
    for (struct uthread **pp = &pk_head; *pp;) {
        struct uthread *u = *pp;
        if (u->pk_deadline_ns && now >= u->pk_deadline_ns) {
            *pp = u->pk_next;
            ln_unslot(u);
            if (fwv_unslot(u)) FWV_COUNT(3);    /* wine-sync: -ETIMEDOUT below */
            u->parked = 0;
            u->pk_next = l;
            l = u;
            continue;
        }
        if (u->pk_deadline_ns && u->pk_deadline_ns < soon) soon = u->pk_deadline_ns;
        pp = &u->pk_next;
    }
    pk_soonest = soon;
    kspin_unlock(&fw_lock);
    return l;
}
static void pk_run_expired(struct uthread *l)
{
    while (l) {
        struct uthread *n = l->pk_next;
        l->pk_next = 0;
        if (l->pk_sleep != 2) l->regs.rax = l->pk_sleep ? 0 : (uint64_t)-ETIMEDOUT;
        l->pk_sleep = 0;
        l->pk_rem_uaddr = 0;
        sched_enqueue(l);
        l = n;
    }
}
/* an AP ends the parked waits that are late, on its way through any system call.  pk_timeouts
 * below is a poller of CPU 0's main loop, which runs with the kernel's lock: whenever one kernel task kept CPU 0 or the
 * lock for a while, every timed futex wait, sleep, poll and lane look on the computer ended that much later.  The parked
 * list needs only fw_lock and the run queue, so the CPU that comes by first ends them; CPU 0 keeps doing it as before, the
 * APs only when it is PK_LATE_NS behind. */
#define PK_LATE_NS 1000000ull
static uint64_t pk_ap_ended;                    /* /proc/lanes: timed waits an AP ended because CPU 0 was late */
static struct { uint32_t n; uint8_t pad[60]; } pk_lc[SMP_MAX_CPUS];   /* each CPU's calls: it looks at the clock every 8th */
static void pk_late_check(int cpu)
{
    uint64_t soon = pk_soonest;
    if (soon == ~0ull || cpu <= 0 || cpu >= SMP_MAX_CPUS || (++pk_lc[cpu].n & 7)) return;
    uint64_t now = clock_ns();
    if (now < soon + PK_LATE_NS) return;
    struct uthread *l = pk_expired(now, PK_LATE_NS);
    if (!l) return;
    if (pk_soonest != ~0ull) tm_need(pk_soonest);
    for (struct uthread *x = l; x; x = x->pk_next) __atomic_add_fetch(&pk_ap_ended, 1, __ATOMIC_RELAXED);
    pk_run_expired(l);
}

/* CPU 0's poller: parked waits whose time is up */
static int pk_timeouts(void *arg)
{
    (void)arg;
    static uint64_t rt_check;                   /* the vDSO's realtime re-checked each second */
    uint64_t ms = clock_ms();
    if (ms - rt_check >= 1000) { rt_check = ms; (void)ux_real_ns(); }
    if (ln_dqn) ln_dq_run();                                             /* p1-ipc: wake-ups the lanes handed on */
    if (ln_kq) ln_kq_wake();
    uint64_t now = clock_ns(), next;
    if (tm_apic0 == ~0u) tm_arm(now);                                    /* once: the others learn CPU 0's number */
    due_wake(now);
    next = pk_soonest < due_soonest ? pk_soonest : due_soonest;
    if (now < pk_soonest) { if (next != ~0ull) tm_need(next); return 0; }
    struct uthread *l = pk_expired(now, 0);
    uint64_t soon = pk_soonest;
    next = soon < due_soonest ? soon : due_soonest;
    if (next != ~0ull) tm_need(next);
    pk_run_expired(l);
    return 0;
}

static long futex_park(struct uthread *t, uint64_t uaddr, uint32_t val, uint64_t uts, uint32_t bits, int absolute,
                       int realtime, struct mm *km, uint64_t ka)            /* wine-sync: km, ka the key (fkey_ap) */
{
    struct mm *mm = t->up->mm;
    if ((uaddr & 3) || !bits) return -EINVAL;
    uint64_t deadline = 0;
    if (uts) {
        int64_t ts[2];
        if (ucopy_in(mm, ts, uts, 16, 0)) return NEED;
        if (ts[0] < 0 || ts[1] < 0 || ts[1] >= 1000000000) return -EINVAL;
        uint64_t ns = (uint64_t)ts[0] * 1000000000ull + (uint64_t)ts[1];
        if (absolute) {
            uint64_t now = realtime ? ux_real_ns() : clock_ns();
            if (ns <= now) return -ETIMEDOUT;
            ns -= now;
        }
        deadline = clock_ns() + ns;
        if (!deadline) deadline = 1;
    }
    uint32_t cur;
    kspin_lock(&fw_lock);
    int r = fx_read(mm, uaddr, &cur);
    kspin_unlock(&fw_lock);
    if (r == -EAGAIN) return NEED;              /* not paged in: CPU 0 faults it in */
    if (r) return r;
    if (cur != val) return -EAGAIN;
    fpu_save_here(t);                           /* before anyone else can run it */
    kspin_lock(&fw_lock);
    r = fx_read(mm, uaddr, &cur);
    if (r == 0 && cur == val) {
        int pend = pk_hold(t);                  /* bots-lost */
        t->pk_mm = km;
        t->pk_uaddr = ka;
        t->pk_bits = bits;
        t->pk_deadline_ns = deadline;
        t->parked = 1;
        t->pk_next = pk_head;
        pk_head = t;
        if (deadline && deadline < pk_soonest) { pk_soonest = deadline; tm_need(deadline); }
        /* a kick (signal, exit) that came before it was on the list saw
         * parked == 0 and would be lost: look again, after a full fence
         * (sched_kick stores kick, fences, then reads parked) */
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if (t->kick || pk_should_stop(t)) {
            pk_unlink_locked(t);
            t->pending = pend;
            kspin_unlock(&fw_lock);
            return NEED;                        /* CPU 0 does the wait and sees it */
        }
    }
    kspin_unlock(&fw_lock);
    if (r == -EAGAIN) return NEED;
    if (r) return r;
    if (cur != val) return -EAGAIN;
    return UX_PARKED;
}

/* nanosleep / clock_nanosleep on an AP: parked like a futex wait
 * (pk_mm 0, so no futex call ever matches it) until the futex-park poller
 * sees the deadline; a signal it does not block ends it with -EINTR and the
 * time left (written by CPU 0's K before the signal is delivered). */
static long sleep_park(struct uthread *t, uint64_t ureq, uint64_t urem, int absolute, int clk)
{
    if (clk < 0 || clk > 7 || !((0xF3 >> clk) & 1)) return NEED;
    int64_t ts[2];
    if (ucopy_in(t->up->mm, ts, ureq, 16, 0)) return NEED;
    if (ts[0] < 0 || ts[1] < 0 || ts[1] >= 1000000000) return -EINVAL;
    uint64_t ns = (uint64_t)ts[0] * 1000000000ull + (uint64_t)ts[1];
    uint64_t now = clock_ns();
    if (absolute) {
        uint64_t base = (clk == 0 || clk == 5) ? ux_real_ns() : now;
        ns = ns > base ? ns - base : 0;
    }
    if (!ns) return 0;
    fpu_save_here(t);
    kspin_lock(&fw_lock);
    int pend = pk_hold(t);                      /* bots-lost */
    t->pk_mm = 0;
    t->pk_uaddr = 0;
    t->pk_bits = 0;
    t->pk_deadline_ns = now + ns;
    t->pk_sleep = 1;
    t->pk_rem_uaddr = absolute ? 0 : urem;
    t->pk_rem_ns = 0;
    t->parked = 1;
    t->pk_next = pk_head;
    pk_head = t;
    if (t->pk_deadline_ns < pk_soonest) { pk_soonest = t->pk_deadline_ns; tm_need(pk_soonest); }
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (t->kick || pk_should_stop(t)) {
        pk_unlink_locked(t);
        t->pk_sleep = 0;
        t->pk_rem_uaddr = 0;
        t->pending = pend;
        kspin_unlock(&fw_lock);
        return NEED;
    }
    kspin_unlock(&fw_lock);
    return UX_PARKED;
}

/* parked waiters on (mm, uaddr) matching bits, up to n: off the list (fw_lock held) */
static int pk_take_locked(struct mm *mm, uint64_t uaddr, int n, uint32_t bits, struct uthread **out)
{
    int c = 0;
    for (struct uthread **pp = &pk_head; *pp && c < n;) {
        struct uthread *u = *pp;
        if (u->pk_mm == mm && u->pk_uaddr == uaddr && (u->pk_bits & bits)) {
            *pp = u->pk_next;
            u->parked = 0;
            u->pk_next = *out;
            *out = u;
            c++;
            continue;
        }
        pp = &u->pk_next;
    }
    return c;
}
static void pk_wake_list(struct uthread *l)
{
    while (l) {
        struct uthread *n = l->pk_next;
        l->pk_next = 0;
        l->regs.rax = 0;
        sched_enqueue(l);
        l = n;
    }
}

/* wine-sync: a futex_waitv that waits the old way, in its thread's K task (fwv_wait): on fwv0_head (fw_lock) */
struct fwv0 {
    struct fwv0 *next;
    const struct fwv_key *k;
    int n;
    volatile int woken;                         /* 1 + the index of the futex a wake took it for */
    struct waitq q;
};
static struct fwv0 *fwv0_head;

static int fwv_find(const struct fwv_key *k, int n, struct mm *mm, uint64_t ka)
{
    for (int j = 0; j < n; j++) if (k[j].ka == ka && k[j].mm == mm) return j;
    return -1;
}
/* fw_lock is held: up to n futex_waitv waiters on (mm, ka) off their lists.  Parked ones onto *pk with rax = the
 * index (the caller runs them with fwv_run), the old way's onto *w0 (woken set; 0: the caller knows there are none) */
static int fwv_take_locked(struct mm *mm, uint64_t ka, int n, struct uthread **pk, struct fwv0 **w0)
{
    int c = 0, left = fwv_parked;
    for (int i = 0; i < FWV_SLOTS + FWV_BIGS && left > 0 && c < n; i++) {
        struct uthread *t = i < FWV_SLOTS ? fwv_slots[i].t : fwv_bigs[i - FWV_SLOTS].t;
        if (!t) continue;
        left--;
        int j = i < FWV_SLOTS ? fwv_find(fwv_slots[i].k, fwv_slots[i].n, mm, ka) : fwv_find(fwv_bigs[i - FWV_SLOTS].k, fwv_bigs[i - FWV_SLOTS].n, mm, ka);
        if (j < 0) continue;
        pk_unlink_locked(t);
        fwv_unslot(t);
        t->regs.rax = (uint64_t)j;
        t->pk_next = *pk;
        *pk = t;
        c++;
    }
    for (struct fwv0 **pp = &fwv0_head; w0 && *pp && c < n;) {
        struct fwv0 *w = *pp;
        int j = fwv_find(w->k, w->n, mm, ka);
        if (j < 0) { pp = &w->next; continue; }
        *pp = w->next;
        w->woken = j + 1;
        w->next = *w0;
        *w0 = w;
        c++;
    }
    return c;
}
static void fwv_run(struct uthread *l)
{
    while (l) {
        struct uthread *n = l->pk_next;
        l->pk_next = 0;
        FWV_COUNT(2);
        sched_enqueue(l);
        l = n;
    }
}

/* an AP's FUTEX_WAKE of a private futex: only parked waiters (CPU 0's waiters
 * need CPU 0's wait queues: NEED).  wine-sync: also of a shared one whose page is in (fkey_ap) */
static long futex_wake_ap(struct mm *mm, uint64_t uaddr, int n, uint32_t bits)
{
    struct uthread *l = 0, *fv = 0;
    kspin_lock(&fw_lock);
    for (struct fwait *w = fw_head; w; w = w->next)
        if (w->mm == mm && w->uaddr == uaddr) { kspin_unlock(&fw_lock); return NEED; }
    for (struct fwv0 *w = fwv0_head; w; w = w->next)                    /* wine-sync */
        if (fwv_find(w->k, w->n, mm, uaddr) >= 0) { kspin_unlock(&fw_lock); return NEED; }
    int c = pk_take_locked(mm, uaddr, n, bits, &l);
    if (c < n && fwv_parked) c += fwv_take_locked(mm, uaddr, n - c, &fv, 0);
    kspin_unlock(&fw_lock);
    pk_wake_list(l);
    fwv_run(fv);
    return c;
}

/* CPU 0: wake up to n waiters on (mm, uaddr) whose bitset meets bits */
int ux_futex_wake(struct mm *mm, uint64_t uaddr, int n, uint32_t bits)
{
    struct fwait *woke = 0;
    struct uthread *pk = 0, *fv = 0;
    struct fwv0 *w0 = 0;
    int c = 0;
    kspin_lock(&fw_lock);
    c = pk_take_locked(mm, uaddr, n, bits, &pk);     /* parked ones first */
    for (struct fwait **pp = &fw_head; *pp && c < n; ) {
        struct fwait *w = *pp;
        if (w->mm == mm && w->uaddr == uaddr && (w->bits & bits)) {
            *pp = w->next;
            w->woken = 1;
            w->next = woke;
            woke = w;
            c++;
            continue;
        }
        pp = &w->next;
    }
    if (c < n && (fwv_parked || fwv0_head)) c += fwv_take_locked(mm, uaddr, n - c, &fv, &w0);    /* wine-sync: futex_waitv */
    kspin_unlock(&fw_lock);
    pk_wake_list(pk);
    fwv_run(fv);
    while (woke) {
        struct fwait *nx = woke->next;
        waitq_wake_all(&woke->q);
        woke = nx;
    }
    while (w0) {
        struct fwv0 *nx = w0->next;
        FWV_COUNT(2);
        waitq_wake_all(&w0->q);
        w0 = nx;
    }
    return c;
}

/* move up to n waiters from uaddr to uaddr2 */
static int futex_requeue(struct mm *mm, uint64_t uaddr, struct mm *mm2, uint64_t uaddr2, int n)
{
    int c = 0;
    kspin_lock(&fw_lock);
    for (struct fwait *w = fw_head; w && c < n; w = w->next)
        if (w->mm == mm && w->uaddr == uaddr) { w->mm = mm2; w->uaddr = uaddr2; c++; }
    for (struct uthread *u = pk_head; u && c < n; u = u->pk_next)
        if (u->pk_mm == mm && u->pk_uaddr == uaddr) { u->pk_mm = mm2; u->pk_uaddr = uaddr2; c++; }
    kspin_unlock(&fw_lock);
    return c;
}

/* read the u32 at uaddr with fw_lock held (no blocking): 0, -EAGAIN (page
 * not in), -EFAULT */
static int fx_read(struct mm *mm, uint64_t uaddr, uint32_t *v)
{
    int r = ucopy_in(mm, v, uaddr, 4, 0);
    return r == -EAGAIN ? -EAGAIN : r ? -EFAULT : 0;
}

static long futex_wait(struct uthread *t, uint64_t uaddr, uint32_t val, uint64_t uts, uint32_t bits, int absolute,
                       int realtime, struct mm *kmm, uint64_t kaddr)
{
    struct mm *mm = t->up->mm;
    uint64_t deadline = 0;
    if (uaddr & 3) return -EINVAL;
    if (!bits) return -EINVAL;
    if (uts) {
        int64_t ts[2];
        if (ucopy_in(mm, ts, uts, 16, 1)) return -EFAULT;
        if (ts[0] < 0 || ts[1] < 0 || ts[1] >= 1000000000) return -EINVAL;
        uint64_t ns = (uint64_t)ts[0] * 1000000000ull + (uint64_t)ts[1];
        if (absolute) {
            uint64_t now = realtime ? ux_real_ns() : clock_ns();
            if (ns <= now) return -ETIMEDOUT;
            ns -= now;
        }
        deadline = clock_ns() + ns;
        if (!deadline) deadline = 1;
    }
    struct fwait w;
    memset(&w, 0, sizeof w);
    w.mm = kmm;
    w.uaddr = kaddr;
    w.bits = bits;
    for (;;) {
        uint32_t cur;
        kspin_lock(&fw_lock);
        int r = fx_read(mm, uaddr, &cur);
        if (r == 0 && cur == val) {
            w.next = fw_head;
            fw_head = &w;
        }
        kspin_unlock(&fw_lock);
        if (r == -EAGAIN) {
            if (vm_fault(mm, uaddr, 4, 1)) return -EFAULT;
            continue;
        }
        if (r) return r;
        if (cur != val) return -EAGAIN;
        break;
    }
    long res = 0;
    t->blocked_on = &w.q;
    for (;;) {
        if (w.woken) break;
        if (ux_should_stop()) { res = -EINTR; break; }     /* exiting, dead, or a swap of linux.ko */
        uint64_t pend = (t->sigpend | (uint64_t)(*proc_sigpend_ptr(t->p) >> 1)) & ~t->sigmask;
        if (pend) { res = -EINTR; break; }
        uint32_t ms = 0;
        if (deadline) {
            uint64_t now = clock_ns();
            if (now >= deadline) { res = -ETIMEDOUT; break; }
            uint64_t left = (deadline - now + 999999) / 1000000;
            ms = left > 3600000 ? 3600000 : (uint32_t)left;
        }
        waitq_wait_ms(&w.q, ms);
    }
    t->blocked_on = 0;
    if (!w.woken) {
        kspin_lock(&fw_lock);
        for (struct fwait **pp = &fw_head; *pp; pp = &(*pp)->next)
            if (*pp == &w) { *pp = w.next; break; }
        kspin_unlock(&fw_lock);
        if (w.woken) res = 0;
    }
    return res;
}

/* wine-sync: fkey on an AP, which may neither fault nor sleep: 0, or NEED (a word of a shared mapping whose page is not in) */
static long fkey_ap(struct mm *mm, uint64_t uaddr, int priv, struct mm **km, uint64_t *ka)
{
    *km = mm;
    *ka = uaddr;
    if (priv) return 0;
    kspin_lock(&mm->lock);
    struct vma *v = mm_vma(mm, uaddr);
    int shared = v && ((v->flags & VM_SHARED) || v->file);
    uint64_t *pte = shared ? pte_walk(mm, uaddr, 0) : 0;
    uint64_t e = pte ? *pte : 0;
    kspin_unlock(&mm->lock);
    if (!shared) return 0;
    if (!(e & PTE_P) || !(e & PTE_US)) return NEED;
    *km = FSHARED;
    *ka = (e & PTE_ADDR) | (uaddr & 0xFFF);     /* as vm_user_pa */
    return 0;
}

/* -------------------------------------------------------------- futex_waitv (wine-sync) */
/* futex_waitv(waiters, nr_futexes, flags, timeout, clockid), 449: wait on up to 128 futex words at once; a wake of any
 * of them (FUTEX_WAKE, WAKE_BITSET, WAKE_OP, REQUEUE's wake) ends it with that word's index.  Proton's fsync waits with
 * it: without it Wine falls back to wineserver's synchronization, a round trip to the server for every wait, and
 * starting Wine took minutes (loader lock held > 60 s).  As Linux: flags 0; each entry {u64 val, u64 uaddr, u32 flags,
 * u32 reserved 0} with FUTEX2_SIZE_U32 (2), optionally FUTEX2_PRIVATE (128), else EINVAL; a value that differs: EAGAIN;
 * the timeout absolute on CLOCK_REALTIME (0) or CLOCK_MONOTONIC (1).  A shared word is keyed by its frame (fkey).
 *  - On an AP, when everything it needs is in memory: parked like futex_park, in one hold of fw_lock (the user's array
 *    read, the keys made and the values compared under it, fw_lock before mm->lock as fx_read), its keys in a slot.
 *  - Else in the thread's K task: a struct fwv0 on fwv0_head and its wait queue, as futex_wait.
 * Every wake looks at both (fwv_take_locked).  Not: FUTEX2_NUMA, sizes other than 32 bits, requeueing a waitv waiter
 * (FUTEX_CMP_REQUEUE wakes it, it does not move it). */

/* the arguments both ways look at first: 0 and *deadline (clock_ns; 0 none, 1 passed already), an error, or NEED */
static long fwv_args(struct uthread *t, int ap, uint64_t *deadline)
{
    uint64_t uw = UARG0(t), uts = UARG3(t);
    uint32_t n = (uint32_t)UARG1(t), flags = (uint32_t)UARG2(t);
    int clk = (int)UARG4(t);
    *deadline = 0;
    if (flags || !n || n > FWV_MAX || !uw) return -EINVAL;
    if (!uts) return 0;
    if (clk != 0 && clk != 1) return -EINVAL;
    int64_t ts[2];
    if (ucopy_in(t->up->mm, ts, uts, 16, !ap)) return ap ? NEED : -EFAULT;
    if (ts[0] < 0 || ts[1] < 0 || ts[1] >= 1000000000) return -EINVAL;
    if (ts[0] > 4000000000ll) return 0;         /* past the year 2096: never */
    uint64_t at = (uint64_t)ts[0] * 1000000000ull + (uint64_t)ts[1];
    uint64_t mono = clock_ns(), now = clk ? mono : ux_real_ns();
    *deadline = at > now ? mono + (at - now) : 1;
    return 0;
}
/* one entry of the user's array (3 words): its address, value and whether it is private; 0 or -EINVAL */
static long fwv_entry(const uint64_t *e, uint64_t *ua, uint32_t *val, int *priv)
{
    uint32_t fl = (uint32_t)e[2];
    if ((e[2] >> 32) || (fl & ~(3u | 128u)) || (fl & 3) != 2 || e[0] > 0xFFFFFFFFull || (e[1] & 3)) return -EINVAL;
    *ua = e[1];
    *val = (uint32_t)e[0];
    *priv = (fl & 128) != 0;
    return 0;
}

/* on an AP: UX_PARKED, a result, or NEED (a page not in, no free slot, a signal: CPU 0's way does it) */
static long fwv_park(struct uthread *t, uint64_t deadline)
{
    struct mm *mm = t->up->mm;
    uint64_t uw = UARG0(t), e[3 * 8];
    int n = (int)(uint32_t)UARG1(t), slot = -1, differ = 0;
    long r = 0;
    fpu_save_here(t);                           /* before anyone else can run it */
    kspin_lock(&fw_lock);
    struct fwv_key *k = 0;
    if (n <= FWV_SMALL) {
        for (int i = 0; i < FWV_SLOTS && slot < 0; i++) if (!fwv_slots[i].t) { slot = i; k = fwv_slots[i].k; }
    } else {
        for (int i = 0; i < FWV_BIGS && slot < 0; i++) if (!fwv_bigs[i].t) { slot = FWV_SLOTS + i; k = fwv_bigs[i].k; }
    }
    if (slot < 0) { kspin_unlock(&fw_lock); return NEED; }
    for (int i = 0; i < n && !r; i += 8) {
        int m = n - i < 8 ? n - i : 8;
        if (ucopy_in(mm, e, uw + (uint64_t)i * 24, (size_t)m * 24, 0)) { r = NEED; break; }
        for (int j = 0; j < m && !r; j++) {
            uint64_t ua;
            uint32_t val, cur;
            int priv;
            r = fwv_entry(e + 3 * j, &ua, &val, &priv);
            if (r || differ) continue;          /* after a value that differs only the entries are checked, as Linux */
            r = fkey_ap(mm, ua, priv, &k[i + j].mm, &k[i + j].ka);
            if (r) break;
            int f = fx_read(mm, ua, &cur);
            if (f) r = f == -EAGAIN ? NEED : f;
            else if (cur != val) differ = 1;
        }
    }
    if (!r && differ) r = -EAGAIN;
    if (!r && deadline == 1) r = -ETIMEDOUT;
    if (r) {
        kspin_unlock(&fw_lock);
        if (r == -EAGAIN) FWV_COUNT(4);
        return r;
    }
    if (slot < FWV_SLOTS) { fwv_slots[slot].n = n; fwv_slots[slot].t = t; }
    else { fwv_bigs[slot - FWV_SLOTS].n = n; fwv_bigs[slot - FWV_SLOTS].t = t; }
    fwv_parked++;
    int pend = pk_hold(t);                      /* bots-lost */
    t->pk_mm = 0;
    t->pk_uaddr = (uint64_t)FWV_MARK << 32 | (uint64_t)slot;
    t->pk_bits = 0;
    t->pk_deadline_ns = deadline;
    t->pk_sleep = 0;
    t->pk_rem_uaddr = 0;
    t->parked = 1;
    t->pk_next = pk_head;
    pk_head = t;
    if (deadline && deadline < pk_soonest) { pk_soonest = deadline; tm_need(deadline); }
    __atomic_thread_fence(__ATOMIC_SEQ_CST);    /* a kick before it was on the list: see futex_park */
    if (t->kick || pk_should_stop(t)) {
        pk_unlink_locked(t);
        fwv_unslot(t);
        t->pending = pend;
        kspin_unlock(&fw_lock);
        return NEED;
    }
    kspin_unlock(&fw_lock);
    FWV_COUNT(0);
    return UX_PARKED;
}

/* the old way, in the thread's K task with the kernel's lock: may fault pages in and sleep */
static long fwv_wait(struct uthread *t, uint64_t deadline)
{
    struct mm *mm = t->up->mm;
    uint64_t uw = UARG0(t), e[3 * 8];
    int n = (int)(uint32_t)UARG1(t);
    long res = 0;
    struct fwv_key *k = kmalloc((size_t)n * (sizeof *k + 16));
    if (!k) return -ENOMEM;
    uint64_t *ua = (uint64_t *)(k + n);
    uint32_t *val = (uint32_t *)(ua + n);
    int priv = 0, two = 0;
    for (int i = 0; i < n && !res; i += 8) {
        int m = n - i < 8 ? n - i : 8;
        if (ucopy_in(mm, e, uw + (uint64_t)i * 24, (size_t)m * 24, 1)) { res = -EFAULT; break; }
        for (int j = 0; j < m && !res; j++) {
            res = fwv_entry(e + 3 * j, &ua[i + j], &val[i + j], &priv);
            if (!res) fkey(mm, ua[i + j], priv, &k[i + j].mm, &k[i + j].ka);
        }
    }
    struct fwv0 w;
    memset(&w, 0, sizeof w);
    w.k = k;
    w.n = n;
    while (!res) {
        int bad = -1, differ = 0, f = 0;
        kspin_lock(&fw_lock);
        for (int i = 0; i < n; i++) {
            uint32_t cur;
            f = fx_read(mm, ua[i], &cur);
            if (f) { bad = i; break; }
            if (cur != val[i]) { differ = 1; break; }
        }
        if (!f && !differ && deadline != 1) { w.next = fwv0_head; fwv0_head = &w; two = 1; }
        kspin_unlock(&fw_lock);
        if (f == -EAGAIN) {
            if (vm_fault(mm, ua[bad], 4, 1)) res = -EFAULT;
            continue;
        }
        if (f) res = f;
        else if (differ) { res = -EAGAIN; FWV_COUNT(4); }
        else if (deadline == 1) res = -ETIMEDOUT;
        break;
    }
    if (!two) {
        kmfree(k);
        return res;
    }
    FWV_COUNT(1);
    t->blocked_on = &w.q;
    for (;;) {
        if (w.woken) break;
        if (ux_should_stop()) { res = -EINTR; break; }     /* exiting, dead, or a swap of linux.ko */
        uint64_t pend = (t->sigpend | (uint64_t)(*proc_sigpend_ptr(t->p) >> 1)) & ~t->sigmask;
        if (pend) { res = -EINTR; break; }
        uint32_t ms = 0;
        if (deadline) {
            uint64_t now = clock_ns();
            if (now >= deadline) { res = -ETIMEDOUT; FWV_COUNT(3); break; }
            uint64_t left = (deadline - now + 999999) / 1000000;
            ms = left > 3600000 ? 3600000 : (uint32_t)left;
        }
        waitq_wait_ms(&w.q, ms);
    }
    t->blocked_on = 0;
    kspin_lock(&fw_lock);
    if (!w.woken)
        for (struct fwv0 **pp = &fwv0_head; *pp; pp = &(*pp)->next)
            if (*pp == &w) { *pp = w.next; break; }
    kspin_unlock(&fw_lock);
    if (w.woken) res = w.woken - 1;             /* a wake that came with the signal or the time: the wake counts, as Linux */
    kmfree(k);
    return res;
}

static long sys_futex_waitv(struct uthread *t, int ap)
{
    uint64_t deadline;
    long r = fwv_args(t, ap, &deadline);
    if (r) return r;
    return ap ? fwv_park(t, deadline) : fwv_wait(t, deadline);
}

/* FUTEX_WAKE_OP: *uaddr2 = op(*uaddr2, oparg) atomically, the old value */
static int futex_atomic_op(struct mm *mm, uint64_t uaddr, uint32_t enc, uint32_t *oldv)
{
    uint32_t op = (enc >> 28) & 7, oparg = (enc >> 12) & 0xFFF;
    if ((enc >> 31) & 1) oparg = 1u << (oparg & 31);
    if (oparg & 0x800 && !((enc >> 31) & 1)) oparg |= 0xFFFFF000u;
    for (int tries = 0; tries < 4; tries++) {
        kspin_lock(&mm->lock);
        uint64_t *pte = pte_walk(mm, uaddr, 0);
        uint64_t e = pte ? *pte : 0;
        if ((e & PTE_P) && (e & PTE_US) && (e & PTE_RW)) {
            volatile uint32_t *v = (volatile uint32_t *)(uintptr_t)((e & PTE_ADDR) + (uaddr & 0xFFF));
            uint32_t o = *v, n;
            do {
                switch (op) {
                case 0: n = oparg; break;
                case 1: n = o + oparg; break;
                case 2: n = o | oparg; break;
                case 3: n = o & ~oparg; break;
                default: n = o ^ oparg; break;
                }
            } while (!__atomic_compare_exchange_n(v, &o, n, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST));
            *pte = e | PTE_A | PTE_D;
            kspin_unlock(&mm->lock);
            *oldv = o;
            return 0;
        }
        kspin_unlock(&mm->lock);
        if (vm_fault(mm, uaddr, 6, 1)) return -EFAULT;
    }
    return -EFAULT;
}

/* priority-inheritance futexes (FUTEX_LOCK_PI 6, UNLOCK_PI 7,
 * TRYLOCK_PI 8, LOCK_PI2 13), without the priority boost.  libdispatch's
 * unfair lock (Telegram) takes the slow path through LOCK_PI on contention and
 * traps (UD2) on any error but EINTR/EAGAIN/EFAULT/ETIMEDOUT; ENOSYS killed it.
 * The word: owner tid (low 30 bits), FUTEX_WAITERS (bit 31), FUTEX_OWNER_DIED
 * (bit 30).  Waiters queue FIFO on pi_head (fw_lock); an unlock with waiters
 * hands the lock to the first one (word = its tid, plus WAITERS when more
 * wait).  A waiter re-checks the owner each second: an owner thread that is
 * gone (no robust-list walk here) is taken over with OWNER_DIED set.  All of
 * it runs on CPU 0 (an AP's PI call is NEED). */
#ifndef EDEADLK
#define EDEADLK 35
#endif
#define FX_WAITERS 0x80000000u
#define FX_OWNER_DIED 0x40000000u
#define FX_TID_MASK 0x3FFFFFFFu
struct piwait {
    struct mm *mm;
    uint64_t uaddr;
    int tid;
    volatile int woken;
    struct waitq q;
    struct piwait *next;
};
static struct piwait *pi_head;
static struct uthread *tid_find(int tid);
/* ux_ptrace.c (included after this file, owner gdb and strace) */
static int  ptr_check_top(struct uthread *t);
static int  ptr_round(struct uthread *t);
static int  ptr_fault(struct uthread *t, int sig, int code, uint64_t addr);
static int  ptr_sys_enter(struct uthread *t, long *nr);
static void ptr_sys_exit(struct uthread *t, long nr);
static void ptr_exec(struct uthread *t);
static int  ptr_clone_child(struct uthread *t, struct uthread *n, int npid, uint64_t flags);
static void ptr_event(struct uthread *t, int ev, uint64_t msg);
static void ptr_forget(int tid);
static void ptr_vfork_done(struct uthread *t, int pid);
static void ptr_exit_event(struct uthread *t, int status);
static int  ptr_intr(struct uthread *t);
static void ptr_undead(struct uthread *t);
static void ptr_gone(struct uthread *t);
static int  ptr_has(int tracer);
static int  ptr_wait(struct uthread *t, int pid, int *st, int opt, int *trapped);
static int  ptr_traced(struct uthread *t);
static struct ptr_e *ptr_find(int tid);
static void ptr_thread_kill(struct uthread *u, int sig);
static long ptr_kill(struct uthread *t, int pid, int sig);
static long sys_ptrace(struct uthread *t, long req, int pid, uint64_t addr, uint64_t data);
static long ptr_vm_rw(struct uthread *t, int pid, uint64_t liov, uint64_t lcnt, uint64_t riov, uint64_t rcnt, uint64_t fl, int write);
static long ptr_proc_open(const char *abs, int flags, int cloexec);
static long pmem_pio(int fd, uint64_t off, void *kbuf, size_t n, int write);
static void ux_auxv_note(struct mm *mm, uint64_t at);
static void ptr_auxv_fork(struct mm *from, struct mm *to);
#define PTR_PARK_AT 0x0000800000000F00ull

/* compare-and-swap the u32 at uaddr, fw_lock held: 0 (*cur = the old value,
 * swapped iff it was expect), -EAGAIN (not present or not writable: fault it) */
static int fx_cas(struct mm *mm, uint64_t uaddr, uint32_t expect, uint32_t nv, uint32_t *cur)
{
    kspin_lock(&mm->lock);
    uint64_t *pte = pte_walk(mm, uaddr, 0);
    uint64_t e = pte ? *pte : 0;
    if (!((e & PTE_P) && (e & PTE_US) && (e & PTE_RW))) {
        kspin_unlock(&mm->lock);
        return -EAGAIN;
    }
    volatile uint32_t *v = (volatile uint32_t *)(uintptr_t)((e & PTE_ADDR) + (uaddr & 0xFFF));
    uint32_t o = expect;
    int ok = __atomic_compare_exchange_n(v, &o, nv, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    *pte = e | PTE_A | (ok ? PTE_D : 0);
    kspin_unlock(&mm->lock);
    *cur = o;
    return 0;
}

static int pi_others_locked(struct mm *km, uint64_t ka, struct piwait *self)
{
    for (struct piwait *w = pi_head; w; w = w->next)
        if (w != self && w->mm == km && w->uaddr == ka) return 1;
    return 0;
}

/* one try, fw_lock held: 0 taken, 1 held by another (WAITERS now set),
 * 2 the word moved under us (try again), -EAGAIN fault, -EDEADLK */
static int pi_try_locked(struct uthread *t, struct mm *mm, uint64_t uaddr, struct mm *km, uint64_t ka,
                         struct piwait *self, int try)
{
    uint32_t cur, got;
    int r = fx_cas(mm, uaddr, 0, (uint32_t)t->tid, &cur);
    if (r) return 3;
    if (cur == 0) {                                     /* free: ours (WAITERS if others queue) */
        if (pi_others_locked(km, ka, self)) {
            (void)fx_cas(mm, uaddr, (uint32_t)t->tid, (uint32_t)t->tid | FX_WAITERS, &got);
        }                                               /* (if that fails, the waiters' 1 s re-check covers it) */
        return 0;
    }
    uint32_t owner = cur & FX_TID_MASK;
    if (owner == (uint32_t)t->tid) return -EDEADLK;
    struct uthread *o = owner ? tid_find((int)owner) : 0;
    if (!o || o->dead) {                                /* no owner, or it is gone: take it over */
        uint32_t nv = (uint32_t)t->tid | FX_OWNER_DIED | (pi_others_locked(km, ka, self) ? FX_WAITERS : 0);
        r = fx_cas(mm, uaddr, cur, nv, &got);
        if (r) return 3;
        return got == cur ? 0 : 2;
    }
    if (try) return -EAGAIN;
    if (!(cur & FX_WAITERS)) {
        r = fx_cas(mm, uaddr, cur, cur | FX_WAITERS, &got);
        if (r) return 3;
        if (got != cur) return 2;
    }
    return 1;
}

static void pi_unlink_locked(struct piwait *w)
{
    for (struct piwait **pp = &pi_head; *pp; pp = &(*pp)->next)
        if (*pp == w) { *pp = w->next; break; }
}

static long futex_lock_pi(struct uthread *t, uint64_t uaddr, uint64_t uts, int try, int realtime,
                          struct mm *km, uint64_t ka)
{
    struct mm *mm = t->up->mm;
    if (uaddr & 3) return -EINVAL;
    uint64_t deadline = 0;
    if (uts && !try) {                                  /* absolute */
        int64_t ts[2];
        if (ucopy_in(mm, ts, uts, 16, 1)) return -EFAULT;
        if (ts[0] < 0 || ts[1] < 0 || ts[1] >= 1000000000) return -EINVAL;
        uint64_t ns = (uint64_t)ts[0] * 1000000000ull + (uint64_t)ts[1];
        uint64_t now = realtime ? ux_real_ns() : clock_ns();
        deadline = clock_ns() + (ns > now ? ns - now : 0);
        if (!deadline) deadline = 1;
    }
    struct piwait w;
    memset(&w, 0, sizeof w);
    w.mm = km;
    w.uaddr = ka;
    w.tid = t->tid;
    int queued = 0;
    long res = 0;
    for (;;) {
        kspin_lock(&fw_lock);
        if (w.woken) {                                  /* handed over by an unlock */
            kspin_unlock(&fw_lock);
            return 0;
        }
        int r = pi_try_locked(t, mm, uaddr, km, ka, queued ? &w : 0, try);
        if (r == 1 && !queued) {                        /* FIFO */
            struct piwait **pp = &pi_head;
            while (*pp) pp = &(*pp)->next;
            w.next = 0;
            *pp = &w;
            queued = 1;
        } else if (r != 1 && r != 2 && r != 3 && queued) {
            pi_unlink_locked(&w);
            queued = 0;
        }
        kspin_unlock(&fw_lock);
        if (r == 2) continue;
        if (r == 3) {
            if (vm_fault(mm, uaddr, 6, 1)) { res = -EFAULT; break; }
            continue;
        }
        if (r != 1) return r;
        if (ux_should_stop()) { res = -EINTR; break; }     /* exiting, dead, or a swap of linux.ko */
        uint64_t pend = (t->sigpend | (uint64_t)(*proc_sigpend_ptr(t->p) >> 1)) & ~t->sigmask;
        if (pend) { res = -EINTR; break; }
        uint32_t ms = 1000;
        if (deadline) {
            uint64_t now = clock_ns();
            if (now >= deadline) { res = -ETIMEDOUT; break; }
            uint64_t left = (deadline - now + 999999) / 1000000;
            if (left < ms) ms = (uint32_t)left;
        }
        t->blocked_on = &w.q;
        waitq_wait_ms(&w.q, ms);
        t->blocked_on = 0;
    }
    if (queued) {
        kspin_lock(&fw_lock);
        if (w.woken) res = 0;                           /* it came to us after all */
        else pi_unlink_locked(&w);
        kspin_unlock(&fw_lock);
    }
    return res;
}

static long futex_unlock_pi(struct uthread *t, uint64_t uaddr, struct mm *km, uint64_t ka)
{
    struct mm *mm = t->up->mm;
    if (uaddr & 3) return -EINVAL;
    for (;;) {
        struct piwait *w = 0;
        uint32_t cur, got;
        kspin_lock(&fw_lock);
        int r = fx_cas(mm, uaddr, 0, 0, &cur);
        if (!r && (cur & FX_TID_MASK) != (uint32_t)t->tid) r = -EPERM;
        if (!r) {
            struct piwait **pp = &pi_head;
            while (*pp && !((*pp)->mm == km && (*pp)->uaddr == ka)) pp = &(*pp)->next;
            uint32_t nv = 0;
            if (*pp) {
                w = *pp;
                nv = (uint32_t)w->tid | (pi_others_locked(km, ka, w) ? FX_WAITERS : 0);
            }
            r = fx_cas(mm, uaddr, cur, nv, &got);
            if (!r && got != cur) r = 2;
            if (!r && w) {
                *pp = w->next;
                w->woken = 1;
            }
        }
        kspin_unlock(&fw_lock);
        if (r == 2) continue;
        if (r == -EAGAIN) {
            if (vm_fault(mm, uaddr, 6, 1)) return -EFAULT;
            continue;
        }
        if (r) return r;
        if (w) waitq_wake_all(&w->q);
        return 0;
    }
}

static long sys_futex(struct uthread *t, int ap)
{
    struct mm *mm = t->up->mm;
    uint64_t uaddr = UARG0(t);
    int op = (int)UARG1(t);
    uint32_t val = (uint32_t)UARG2(t);
    int cmd = op & 127, realtime = (op & 256) != 0, priv = (op & 128) != 0;
    if (ap) {
        struct mm *am = mm;                     /* wine-sync: a shared word (Proton's fsync, process-shared locks) without the */
        uint64_t aa = uaddr;                    /* kernel's lock too, keyed as fkey does when its page is in */
        if (cmd != 0 && cmd != 1 && cmd != 9 && cmd != 10) return NEED;
        if (!priv && fkey_ap(mm, uaddr, 0, &am, &aa)) return NEED;
        if (cmd == 1) return futex_wake_ap(am, aa, (int)val, 0xFFFFFFFFu);
        if (cmd == 10) return (uint32_t)UARG5(t) ? futex_wake_ap(am, aa, (int)val, (uint32_t)UARG5(t)) : -EINVAL;
        if (cmd == 0) return futex_park(t, uaddr, val, UARG3(t), 0xFFFFFFFFu, 0, 0, am, aa);
        return futex_park(t, uaddr, val, UARG3(t), (uint32_t)UARG5(t), 1, realtime, am, aa);
    }
    struct mm *km, *km2;
    uint64_t ka, ka2;
    fkey(mm, uaddr, priv, &km, &ka);
    switch (cmd) {
    case 0: return futex_wait(t, uaddr, val, UARG3(t), 0xFFFFFFFFu, 0, 0, km, ka);
    case 9: return futex_wait(t, uaddr, val, UARG3(t), (uint32_t)UARG5(t), 1, realtime, km, ka);
    case 1: return ux_futex_wake(km, ka, (int)val, 0xFFFFFFFFu);
    case 10: return (uint32_t)UARG5(t) ? ux_futex_wake(km, ka, (int)val, (uint32_t)UARG5(t)) : -EINVAL;
    case 3:
    case 4: {
        if (cmd == 4) {
            uint32_t cur;
            if (ucopy_in(mm, &cur, uaddr, 4, 1)) return -EFAULT;
            if (cur != (uint32_t)UARG5(t)) return -EAGAIN;
        }
        int n = ux_futex_wake(km, ka, (int)val, 0xFFFFFFFFu);
        fkey(mm, UARG4(t), priv, &km2, &ka2);
        return n + futex_requeue(km, ka, km2, ka2, (int)UARG3(t)); }
    case 5: {
        uint32_t enc = (uint32_t)UARG5(t), old;
        if (futex_atomic_op(mm, UARG4(t), enc, &old)) return -EFAULT;
        int n = ux_futex_wake(km, ka, (int)val, 0xFFFFFFFFu);
        fkey(mm, UARG4(t), priv, &km2, &ka2);
        uint32_t cmp = (enc >> 24) & 15, carg = enc & 0xFFF;
        int ok;
        switch (cmp) {
        case 0: ok = old == carg; break;
        case 1: ok = old != carg; break;
        case 2: ok = (int32_t)old < (int32_t)carg; break;
        case 3: ok = (int32_t)old <= (int32_t)carg; break;
        case 4: ok = (int32_t)old > (int32_t)carg; break;
        default: ok = (int32_t)old >= (int32_t)carg; break;
        }
        if (ok) n += ux_futex_wake(km2, ka2, (int)UARG3(t), 0xFFFFFFFFu);
        return n; }
    case 6: return futex_lock_pi(t, uaddr, UARG3(t), 0, 1, km, ka);
    case 13: return futex_lock_pi(t, uaddr, UARG3(t), 0, realtime, km, ka);
    case 8: return futex_lock_pi(t, uaddr, 0, 1, 0, km, ka);
    case 7: return futex_unlock_pi(t, uaddr, km, ka);
    }
    return -ENOSYS;
}

/* -------------------------------------------------------------- signals */
/* discord-mic: FUTEX_LOCK_PI and LOCK_PI2 that a signal ends run again after the handler, with SA_RESTART or
 * without, as Linux's -ERESTARTNOINTR.  glibc counts on it: pthread_mutex_lock of a priority-inheritance mutex takes every
 * answer but ESRCH and EDEADLK for "the lock is mine", so an EINTR let a second thread in while the owner still held it.
 * libpulse's main-loop lock is such a mutex (pa_mutex_new(true, true)):  RS_ALWAYS rides in restart_nr above any call's
 * number */
#define RS_ALWAYS (1L << 40)
static int pi_lock_op(int op) { op &= 127; return op == 6 || op == 13; }
static int sig_default_ignored(int s)
{
    return s == SIGCHLD || s == SIGCONT || s == SIGURG || s == SIGWINCH;
}

/* poll, select and epoll_wait count in ns (clock_ns), -1 without a limit: in whole milliseconds they ended up to 1 ms too early, and rounded up to 2 ms late */
static int64_t ms_ns(int ms) { return ms < 0 ? -1 : (int64_t)ms * 1000000; }
static int64_t ts_ns(int64_t s, int64_t ns) { return s < 0 || ns < 0 ? 0 : s > 4000000000ll || ns > 4000000000000000000ll ? -1 : s * 1000000000 + ns; }
static uint64_t until(int64_t timeout_ns) { return timeout_ns > 0 ? clock_ns() + (uint64_t)timeout_ns : 0; }

/* a signal for this one thread (tgkill, pthread_kill) that ends a wait; those that it ignores are dropped, as ux_check does */
static int sig_for_thread(struct uthread *t)
{
    uint64_t pend;
    if (ptr_n && ptr_intr(t)) return 1;                 /* PTRACE_INTERRUPT (ux_ptrace.c) */
    while ((pend = t->sigpend & ~(t->sigmask & ~UNBLOCKABLE))) {
        int s = __builtin_ctzll(pend) + 1;
        uint64_t h = t->up->sa[s].handler;
        if (h > 1 || (h == 0 && !sig_default_ignored(s) && s != SIGSTOP && s != SIGTSTP)) return 1;
        if (ptr_n && ptr_find(t->tid)) return 1;        /* traced: it stops for every signal (ux_ptrace.c) */
        t->sigpend &= ~SIGB(s);
    }
    return 0;
}
/* proc_block for calls of programs.  The core looks at the signals of the process alone: a recv that pthread_kill was to end woke up, found nothing and slept
 * on for ever.  Looked at before each sleep and not after it: who waits looks for what it waits for first */
int ux_wait(struct waitq *q, uint32_t ms)
{
    struct uthread *t = ux_cur();
    return t && sig_for_thread(t) ? -EINTR : proc_block(q, ms);
}

/* -------------------------------------------------------------- what Wine asks for besides (wine-sync) */
/* personality(2), 135: Linux keeps a value per process that fork and exec hand on; 0xffffffff asks for it.  Kept here for
 * the processes that set something else than 0 (PER_LINUX), so that a program that sets ADDR_NO_RANDOMIZE and starts
 * itself again (a known pattern) sees it set and does not do it for ever.  Nothing here acts on it. */
#define PERS_N 128
struct upers { const struct uproc *up; uint32_t v; };
static struct upers pers_tab[PERS_N];
static uint32_t pers_get(const struct uproc *up)
{
    for (int i = 0; i < PERS_N; i++) if (pers_tab[i].up == up) return pers_tab[i].v;
    return 0;
}
static void pers_set(const struct uproc *up, uint32_t v)
{
    struct upers *free = 0;
    for (int i = 0; i < PERS_N; i++) {
        if (pers_tab[i].up == up) {
            if (v) pers_tab[i].v = v;
            else pers_tab[i].up = 0;
            return;
        }
        if (!free && !pers_tab[i].up) free = &pers_tab[i];
    }
    if (v && free) { free->v = v; free->up = up; }
}
static long sys_personality(struct uthread *t, uint32_t v)
{
    uint32_t old = pers_get(t->up);
    if (v != 0xFFFFFFFFu) pers_set(t->up, v);
    return old;
}

/* modify_ldt(2), 154: no LDT here (DeviOS's descriptor table has no place for one).  Reading it gives what Linux gives a
 * process that never wrote one: 0 bytes; the default LDT (2) is zeros, up to 128 bytes; writing (1, 0x11) is ENOSYS, as
 * a Linux built without CONFIG_MODIFY_LDT_SYSCALL answers.  Wine's ldt_set_entry says "modify_ldt" with perror and goes
 * on; only 32-bit Windows code (WoW64) needs LDT entries, and that does not run here anyway (no Linux-like 0x23 code
 * segment). */
static long sys_modify_ldt(struct uthread *t, int func, uint64_t ptr, uint64_t count)
{
    if (func == 0) return 0;
    if (func == 2) {
        uint64_t n = count > 128 ? 128 : count;
        return n && uzero(t->up->mm, ptr, n, 1) ? -EFAULT : (long)n;
    }
    return -ENOSYS;
}

/* rt_sigqueueinfo (129) and rt_tgsigqueueinfo (297): a signal with the sender's siginfo (si_code, si_value ...).  The
 * signal goes as kill/tgkill send it; its 128 bytes wait here, keyed by (process, thread 0 = any, signal), until
 * sig_frame gives the signal to a handler (one per key: signals do not queue here, the last info wins).  A signal from
 * 32 up to a process goes to a thread that does not block it (the core's process signals are 1-31). */
#define SQ_N 32
struct sqinfo { const struct uproc *up; int tid, sig; uint8_t si[128]; };
static struct sqinfo sq_tab[SQ_N];
static int sq_used, sq_next;
static void sq_put(const struct uproc *up, int tid, int sig, const uint8_t *si)
{
    struct sqinfo *e = 0;
    for (int i = 0; i < SQ_N && !e; i++) if (sq_tab[i].up == up && sq_tab[i].tid == tid && sq_tab[i].sig == sig) e = &sq_tab[i];
    for (int i = 0; i < SQ_N && !e; i++) if (!sq_tab[i].up) { e = &sq_tab[i]; sq_used++; }
    if (!e) e = &sq_tab[sq_next++ % SQ_N];              /* full: the oldest place goes */
    memcpy(e->si, si, sizeof e->si);
    put32(e->si, (uint32_t)sig);                        /* si_signo, as Linux */
    e->up = up;
    e->tid = tid;
    e->sig = sig;
}
static void sq_drop(struct sqinfo *e) { if (e->up) { e->up = 0; sq_used--; } }
static int sq_take(struct uthread *t, int sig, uint8_t *si)
{
    for (int i = 0; i < SQ_N && sq_used; i++) {
        struct sqinfo *e = &sq_tab[i];
        if (e->up == t->up && e->sig == sig && (!e->tid || e->tid == t->tid)) {
            memcpy(si, e->si, sizeof e->si);
            sq_drop(e);
            return 1;
        }
    }
    return 0;
}
static void wine_up_gone(const struct uproc *up)
{
    pers_set(up, 0);
    for (int i = 0; i < SQ_N && sq_used; i++) if (sq_tab[i].up == up) sq_drop(&sq_tab[i]);
}
static void ut_signal(struct uthread *u, int sig)          /* as find_thread_kill */
{
    u->sigpend |= SIGB(sig);
    if (u->blocked_on && u->blocked_on != &u->kwq) waitq_wake_all(u->blocked_on);
    if (u->where != T_CPU0) sched_kick(u);
}
static struct uproc *up_of_pid(int pid)
{
    for (struct uproc *u = ux_all; u; u = u->next_all) if (u->p && !u->exiting && proc_pid(u->p) == pid) return u;
    return 0;
}
/* tgid < 0: rt_sigqueueinfo to the process tid; else rt_tgsigqueueinfo to thread tid of tgid */
static long sys_sigqueue(struct uthread *t, int tgid, int tid, int sig, uint64_t uinfo)
{
    uint8_t si[128];
    int32_t code;
    if (ucopy_in(t->up->mm, si, uinfo, sizeof si, 1)) return -EFAULT;
    if (tgid >= 0 && (tgid <= 0 || tid <= 0)) return -EINVAL;
    memcpy(&code, si + 8, 4);
    int to = tgid < 0 ? tid : tgid;
    if ((code >= 0 || code == -6) && tid != t->tid) return -EPERM;     /* nobody poses as the kernel or as kill/tkill (Linux: to itself only) */
    if (sig < 0 || sig > 64) return -EINVAL;
    if (to <= 0) return -ESRCH;
    struct uproc *up = up_of_pid(to);
    if (tgid >= 0) {                                    /* one thread */
        if (!up) return -ESRCH;
        for (struct uthread *u = up->threads; u; u = u->next)
            if (u->tid == tid && !u->dead) {
                if (sig) { sq_put(up, tid, sig, si); ut_signal(u, sig); }
                return 0;
            }
        return -ESRCH;
    }
    if (!up) return sig < 32 ? proc_kill(to, sig) : proc_kill(to, 0) ? -ESRCH : -EINVAL;   /* not a Linux program: no info */
    if (!sig) return 0;
    sq_put(up, 0, sig, si);
    if (sig < 32) {
        long r = proc_kill(to, sig);
        if (r) for (int i = 0; i < SQ_N; i++) if (sq_tab[i].up == up && !sq_tab[i].tid && sq_tab[i].sig == sig) sq_drop(&sq_tab[i]);
        return r;
    }
    struct uthread *u = up->threads, *pick = 0;
    for (; u && !pick; u = u->next) if (!u->dead && !(u->sigmask & SIGB(sig))) pick = u;
    if (!pick) pick = up->main ? up->main : up->threads;
    if (!pick) return -ESRCH;
    ut_signal(pick, sig);
    return 0;
}

/* push a signal frame for sig and enter its handler; 0 or -EFAULT */
static int sig_frame(struct uthread *t, int sig, int code, uint64_t addr, int fault)
{
    struct ksigaction *sa = &t->up->sa[sig];
    struct mm *mm = t->up->mm;
    struct uregs *r = &t->regs;
    if (t->restart_nr >= 0) {
        if ((sa->flags & SA_RESTART) || (t->restart_nr & RS_ALWAYS)) { r->rax = (uint64_t)(t->restart_nr & ~RS_ALWAYS); r->rip -= 2; }
        t->restart_nr = -1;
    }
    uint64_t sp = r->rsp;
    int onstack = t->ss_size && sp > t->ss_sp && sp <= t->ss_sp + t->ss_size;
    if ((sa->flags & SA_ONSTACK) && t->ss_size && !(t->ss_flags & SS_DISABLE) && !onstack)
        sp = t->ss_sp + t->ss_size;
    else
        sp -= 128;                                  /* the red zone */
    uint32_t fsz = fpu_area_size();
    fpu_save_here(t);
    uint64_t fp = (sp - fsz) & ~63ull;
    uint64_t f = ((fp - FRAME_SIZE) & ~15ull) - 8;
    uint8_t *k = kzalloc(FRAME_SIZE);
    if (!k) return -EFAULT;
    put64(k + 0, sa->restorer);
    put64(k + 24, t->ss_sp);
    put32(k + 32, onstack ? SS_ONSTACK : t->ss_size ? 0 : SS_DISABLE);
    put64(k + 40, t->ss_size);
    uint64_t g[24];
    g[0] = r->r8; g[1] = r->r9; g[2] = r->r10; g[3] = r->r11;
    g[4] = r->r12; g[5] = r->r13; g[6] = r->r14; g[7] = r->r15;
    g[8] = r->rdi; g[9] = r->rsi; g[10] = r->rbp; g[11] = r->rbx;
    g[12] = r->rdx; g[13] = r->rax; g[14] = r->rcx; g[15] = r->rsp;
    g[16] = r->rip; g[17] = r->rflags;
    g[18] = UCODE64_SEL | (uint64_t)UDATA_SEL << 48;
    g[19] = fault ? r->err : 0;
    g[20] = fault ? r->vec : 0;
    g[21] = t->has_saved_mask ? t->saved_mask : t->sigmask;
    g[22] = fault ? addr : 0;
    g[23] = fp;
    memcpy(k + 48, g, sizeof g);
    put64(k + 304, t->has_saved_mask ? t->saved_mask : t->sigmask);
    put32(k + 312, (uint32_t)sig);
    put32(k + 320, (uint32_t)code);
    if (fault) put64(k + 328, addr);
    else put32(k + 328, (uint32_t)addr);            /* si_pid */
    if (!fault && sq_used) sq_take(t, sig, k + 312);    /* wine-sync: rt_sigqueueinfo's info */
    int e = ucopy_out(mm, fp, t->fpu, fsz, 1);
    if (!e) e = ucopy_out(mm, f, k, FRAME_SIZE, 1);
    kmfree(k);
    if (e) return -EFAULT;
    r->rsp = f;
    r->rip = sa->handler;
    r->rdi = (uint64_t)sig;
    r->rsi = f + 312;
    r->rdx = f + 8;
    r->rax = 0;
    r->rflags &= ~0x500ull;                         /* TF, DF */
    if (t->has_saved_mask) t->has_saved_mask = 0;
    t->sigmask |= sa->mask;
    if (!(sa->flags & SA_NODEFER)) t->sigmask |= SIGB(sig);
    t->sigmask &= ~UNBLOCKABLE;
    if (sa->flags & SA_RESETHAND) {
        sa->handler = 0;
        if (sig < 32) proc_signal(sig, PROC_SIG_DFL);
    }
    fpu_init_thread(t);
    return 0;
}

static long sys_sigreturn(struct uthread *t)
{
    struct uregs *r = &t->regs;
    struct mm *mm = t->up->mm;
    uint64_t f = r->rsp - 8;
    uint8_t *k = kmalloc(FRAME_SIZE);
    if (!k) return -ENOMEM;
    if (ucopy_in(mm, k, f, FRAME_SIZE, 1)) {
        kmfree(k);
        t->sigpend |= SIGB(SIGSEGV);
        return (long)r->rax;
    }
    uint64_t g[24];
    memcpy(g, k + 48, sizeof g);
    r->r8 = g[0]; r->r9 = g[1]; r->r10 = g[2]; r->r11 = g[3];
    r->r12 = g[4]; r->r13 = g[5]; r->r14 = g[6]; r->r15 = g[7];
    r->rdi = g[8]; r->rsi = g[9]; r->rbp = g[10]; r->rbx = g[11];
    r->rdx = g[12]; r->rax = g[13]; r->rcx = g[14]; r->rsp = g[15];
    r->rip = g[16]; r->rflags = g[17];
    t->sigmask = get64(k + 304) & ~UNBLOCKABLE;
    kmfree(k);
    if (g[23]) {
        uint32_t fsz = fpu_area_size();
        uint8_t *tmp = kmalloc(fsz);
        if (tmp && !ucopy_in(mm, tmp, g[23], fsz, 1)) {
            fpu_save_here(t);
            fpu_sanitize(tmp);
            memcpy(t->fpu, tmp, fsz);
        }
        kmfree(tmp);
    }
    t->restart_nr = -1;
    return (long)r->rax;
}

static void role_set(int pid, const char *nm);
static void ux_group_exit(struct uthread *t, int wstatus) __attribute__((noreturn));
static void ux_thread_end(struct uthread *t) __attribute__((noreturn));
static void ln_init(void);                              /* ux_lane.c */

static int ux_where(struct mm *mm, uint64_t addr, char *b, size_t cap, int code);
static void ux_fatal(struct uthread *t, int sig)
{
    ux_group_exit(t, sig & 0x7F);
}

/* A fault that the
 * program's own handler takes is one short line at KLOG_INFO (no telemetry event): the first of a process, then at most one each
 * UX_FQ_MS with the count since the line before.  A fault that ends the program keeps its full lines (dv-crashsend reads them),
 * so the short line has neither " (vector " nor ": rip in ".  The table is at file level with a name of its own (a new static
 * local renumbers linux.c's, which then lose their data in a live update); it replaces the first reports' count by pid
 * (ux_flog, telemetry) */
#define UX_FQ_MS   300000
#define UX_FQ_PIDS 64
static struct { int pid; uint32_t n; uint64_t said, last; } ux_fq[UX_FQ_PIDS];
/* a fault that t's handler took (its frame is built): the line, if one is due.  *at keeps the slot of the pid in *who */
static void ux_fq_note(struct uthread *t, int sig, uint64_t rip, uint64_t addr, int *who, int *at)
{
    int pid = proc_pid(t->p), k = *at;
    uint64_t now = clock_ms();
    if (*who != pid || k < 0 || k >= UX_FQ_PIDS || ux_fq[k].pid != pid) {
        k = -1;
        int old = 0;
        for (int i = 0; i < UX_FQ_PIDS && k < 0; i++) {
            if (ux_fq[i].pid == pid) k = i;
            else if (ux_fq[i].last < ux_fq[old].last) old = i;     /* else the one that faulted longest ago (a free one: 0) */
        }
        if (k < 0) {
            k = old;
            ux_fq[k].pid = pid;
            ux_fq[k].n = 0;
            ux_fq[k].said = now;
            klog(KLOG_INFO, "linux: pid %d (%s): its own handler takes its %s at rip %llx, address %llx; such faults are counted, "
                 "a line every %d minutes", pid, proc_name(t->p), proc_signame(sig), (unsigned long long)rip,
                 (unsigned long long)addr, UX_FQ_MS / 60000);
        } else ux_fq[k].n++;
        *who = pid;
        *at = k;
    } else ux_fq[k].n++;
    ux_fq[k].last = now;
    if (ux_fq[k].n && now - ux_fq[k].said >= UX_FQ_MS) {
        klog(KLOG_INFO, "linux: pid %d (%s): %u more faults taken by its own handler in %llu s, the last %s at rip %llx",
             pid, proc_name(t->p), ux_fq[k].n, (unsigned long long)((now - ux_fq[k].said) / 1000), proc_signame(sig),
             (unsigned long long)rip);
        ux_fq[k].n = 0;
        ux_fq[k].said = now;
    }
}
/* a CPU fault in the program: its handler, or the end of the process */
static void ux_fault(struct uthread *t, int sig, int code, uint64_t addr)
{
    struct ksigaction *sa = &t->up->sa[sig];
    if (ptr_n && ptr_fault(t, sig, code, addr)) return; /* traced: its tracer sees it first (ux_ptrace.c) */
    if (FENCED(t)) {                                    /* one line, and not one for each */
        fence_fault(t, sig, addr);
        goto deliver;
    }
    /* fault-quiet: Java's null checks, stack guards and safepoints are SIGSEGVs its handler takes, thousands a
     * second: one that its handler takes is counted (ux_fq_note); one it cannot take (no frame) gets the full lines below */
    if (sa->handler > 1 && !(t->sigmask & SIGB(sig))) {
        static int fl_pid, fl_n;                        /* the last pid that took one, and its slot in ux_fq (kept as */
        uint64_t rip = t->regs.rip;                     /* they were: a static local less renumbers linux.c's) */
        if (sig_frame(t, sig, code, addr, 1) == 0) {
            ux_fq_note(t, sig, rip, addr, &fl_pid, &fl_n);
            return;
        }
    }
    klog(KLOG_WARN, "linux: pid %d tid %d (%s): %s (vector %llu) at rip %llx, address %llx",
         proc_pid(t->p), t->tid, proc_name(t->p), proc_signame(sig), (unsigned long long)t->regs.vec,
         (unsigned long long)t->regs.rip, (unsigned long long)addr);
    if (t->regs.vec == 14) {                            /* what the page fault hit */
        struct mm *mm = t->up->mm;
        kspin_lock(&mm->lock);
        struct vma *v = mm_vma(mm, addr);
        uint64_t vs = v ? v->start : 0, ve = v ? v->end : 0;
        uint32_t vp = v ? v->prot : 0, vf = v ? v->flags : 0;
        kspin_unlock(&mm->lock);
        klog(KLOG_WARN, "linux: pid %d tid %d: fault err %llx rsp %llx; vma %llx-%llx prot %u flags %x",
             proc_pid(t->p), t->tid, (unsigned long long)t->regs.err, (unsigned long long)t->regs.rsp,
             (unsigned long long)vs, (unsigned long long)ve, vp, vf);
    }
    uint8_t cb[24], stk[64];                              /* the code at rip and the stack, for every fault (a trap */
    struct mm *mm = t->up->mm;                          /* is #UD): found in the libraries on the PC */
    if (!ucopy_in(mm, cb, t->regs.rip, sizeof cb, 1) && !ucopy_in(mm, stk, t->regs.rsp, sizeof stk, 1)) {
        char hx[2 * sizeof cb + 1], hs[2 * sizeof stk + 1];
        for (unsigned i = 0; i < sizeof cb; i++) ksnprintf(hx + 2 * i, 3, "%02x", cb[i]);
        for (unsigned i = 0; i < sizeof stk; i++) ksnprintf(hs + 2 * i, 3, "%02x", stk[i]);
        klog(KLOG_WARN, "linux: pid %d: code %s stack %s", proc_pid(t->p), hx, hs);
    }
    {                                                   /* rip's library and offset, and the */
        char w[96], ra[200];                            /* stack's words that point into code (return */
        uint64_t sw[32];                                /* addresses, most of them) */
        int rl = 0, nra = 0;
        if (!ux_where(mm, t->regs.rip, w, sizeof w, 0)) strlcpy(w, "unmapped", sizeof w);
        ra[0] = 0;
        if (!ucopy_in(mm, sw, t->regs.rsp, sizeof sw, 1))
            for (unsigned i = 0; i < 32 && nra < 4; i++) {
                char e[96];
                if (sw[i] < 0x1000 || !ux_where(mm, sw[i], e, sizeof e, 1)) continue;
                rl += ksnprintf(ra + rl, sizeof ra - (size_t)rl, " %s", e);
                nra++;
            }
        klog(KLOG_WARN, "linux: pid %d: rip in %s; on the stack:%s", proc_pid(t->p), w, nra ? ra : " (no code addresses)");
    }
deliver:
    if (sa->handler > 1 && !(t->sigmask & SIGB(sig)) && sig_frame(t, sig, code, addr, 1) == 0) return;
    ux_fatal(t, sig);
}

/* before the thread goes back to user mode: exits, then signals */
static void ux_check(struct uthread *t)
{
    t->kick = 0;
    if ((ptr_n || t->regs.rip == PTR_PARK_AT) && ptr_check_top(t)) return;   /* stopped by its tracer (ux_ptrace.c) */
    if (t->restart_nr >= 0 && (long)t->regs.rax == t->restart_nr) {    /* bots-lost: a call an AP handed over, its vector erased */
        t->regs.rip -= 2;                                               /* back on the syscall instruction (rax is still its number) */
        if (__atomic_add_fetch(&pk_lost, 1, __ATOMIC_RELAXED) == 1)
            klog(KLOG_INFO, "linux: pid %d: call %ld from an AP was nearly skipped by CPU 0, it runs again (/proc/lanes counts them)",
                 proc_pid(t->p), t->restart_nr);
        t->restart_nr = -1;
    }
    if (ln_mine(t) && pk_should_stop(t)) ln_intr(t);
    for (int round = 0; round < 8; round++) {
        if (t->up->exiting || t->dead) ux_thread_end(t);
        if (ptr_n) {                                    /* traced: signal-delivery stops (ux_ptrace.c) */
            int pr = ptr_round(t);
            if (pr < 0) return;
            if (pr == 0) continue;
            if (pr == 1) break;
        }
        uint64_t tp = t->sigpend & ~(t->sigmask & ~UNBLOCKABLE);
        int s = 0;
        if (tp) {
            s = __builtin_ctzll(tp) + 1;
            t->sigpend &= ~SIGB(s);
            uint64_t h = t->up->sa[s].handler;
            if (h == 1 || (h == 0 && (sig_default_ignored(s) || s == SIGSTOP || s == SIGTSTP))) continue;
            if (h == 0) ux_fatal(t, s);
            ln_tc_sig(t);                               /* smp-net 2: a send the lanes began ends first (ux_lane.c) */
            if (sig_frame(t, s, -6, (uint64_t)proc_pid(t->p), 0)) ux_fatal(t, SIGSEGV);
            break;
        }
        s = proc_ux_signal(t->p, (uint32_t)(t->sigmask << 1));
        if (s < 0) ux_fatal(t, -s);
        if (s == 0 && ptr_n && ptr_find(t->tid)) continue;    /* traced while it was stopped in there: its tracer's stops (ux_ptrace.c) */
        if (s == 0) break;
        if (t->up->sa[s].handler > 1) {
            ln_tc_sig(t);
            if (sig_frame(t, s, s == SIGCHLD, (uint64_t)t->up->si_from[s], 0)) ux_fatal(t, SIGSEGV);
            break;
        }
    }
    if (t->has_saved_mask) {
        t->sigmask = t->saved_mask;
        t->has_saved_mask = 0;
    }
    if (t->restart_nr >= 0) {
        t->regs.rax = (uint64_t)(t->restart_nr & ~RS_ALWAYS);
        t->regs.rip -= 2;
        t->restart_nr = -1;
    }
}

static long sys_sigaction(struct uthread *t)
{
    int sig = (int)UARG0(t);
    uint64_t act = UARG1(t), oact = UARG2(t);
    struct mm *mm = t->up->mm;
    if (sig < 1 || sig > 64 || UARG3(t) != 8) return -EINVAL;
    struct ksigaction *sa = &t->up->sa[sig], n;
    if (act) {
        if (sig == SIGKILL || sig == SIGSTOP) return -EINVAL;
        if (ucopy_in(mm, &n, act, sizeof n, 1)) return -EFAULT;
    }
    if (oact && ucopy_out(mm, oact, sa, sizeof *sa, 1)) return -EFAULT;
    if (act) {
        *sa = n;
        sa->mask &= ~UNBLOCKABLE;
        if (sig < 32) proc_signal(sig, n.handler == 0 ? PROC_SIG_DFL : n.handler == 1 ? PROC_SIG_IGN : PROC_SIG_CATCH);
        if (n.handler == 1) t->sigpend &= ~SIGB(sig);
    }
    return 0;
}

static long sys_sigprocmask(struct uthread *t, int ap)
{
    int how = (int)UARG0(t);
    uint64_t set = UARG1(t), old = UARG2(t), n = 0;
    struct mm *mm = t->up->mm;
    if (UARG3(t) != 8) return -EINVAL;
    if (set) {
        int r = ucopy_in(mm, &n, set, 8, !ap);
        if (r) return r == -EAGAIN ? NEED : -EFAULT;
        if (how < 0 || how > 2) return -EINVAL;
    }
    if (old) {
        int r = ucopy_out(mm, old, &t->sigmask, 8, !ap);
        if (r) return r == -EAGAIN ? NEED : -EFAULT;
    }
    if (set) {
        if (how == 0) t->sigmask |= n;
        else if (how == 1) t->sigmask &= ~n;
        else t->sigmask = n;
        t->sigmask &= ~UNBLOCKABLE;
    }
    return 0;
}

static long sys_sigaltstack(struct uthread *t)
{
    struct mm *mm = t->up->mm;
    uint64_t ss = UARG0(t), oss = UARG1(t);
    uint64_t sp = t->regs.rsp;
    int onstack = t->ss_size && sp > t->ss_sp && sp <= t->ss_sp + t->ss_size;
    if (oss) {
        uint8_t b[24];
        memset(b, 0, sizeof b);
        put64(b, t->ss_sp);
        put32(b + 8, onstack ? SS_ONSTACK : t->ss_size ? 0 : SS_DISABLE);
        put64(b + 16, t->ss_size);
        if (ucopy_out(mm, oss, b, 24, 1)) return -EFAULT;
    }
    if (ss) {
        uint8_t b[24];
        if (ucopy_in(mm, b, ss, 24, 1)) return -EFAULT;
        if (onstack) return -EPERM;
        uint32_t fl;
        memcpy(&fl, b + 8, 4);
        if (fl & SS_DISABLE) { t->ss_sp = t->ss_size = 0; t->ss_flags = SS_DISABLE; return 0; }
        if (get64(b + 16) < 2048) return -ENOMEM;
        t->ss_sp = get64(b);
        t->ss_size = get64(b + 16);
        t->ss_flags = 0;
    }
    return 0;
}

static uint64_t pending_mask(struct uthread *t)
{
    return t->sigpend | (uint64_t)(*proc_sigpend_ptr(t->p) >> 1);
}

static long sys_sigsuspend(struct uthread *t, uint64_t umask)
{
    uint64_t m = t->sigmask;
    if (umask) {
        if (UARG1(t) != 8) return -EINVAL;
        if (ucopy_in(t->up->mm, &m, umask, 8, 1)) return -EFAULT;
    }
    t->saved_mask = t->sigmask;
    t->has_saved_mask = 1;
    t->sigmask = m & ~UNBLOCKABLE;
    struct waitq q = { 0 };
    for (;;) {
        if (pending_mask(t) & ~t->sigmask) break;
        if (t->up->exiting || t->dead) break;
        if (proc_block(&q, 0) == -EINTR && ux_should_stop() && !t->up->exiting && !t->dead) {
            /* a swap of linux.ko asks the thread to unwind: the gate runs the call again in the new code (with the caller's
             * mask, so the old one comes back first).  Looping here instead spun on CPU 0 until the watchdog (the test PC,
             * 298.28) */
            t->sigmask = t->saved_mask;
            t->has_saved_mask = 0;
            return -EINTR;
        }
    }
    return -EINTR;
}

static int find_thread_kill(struct uthread *t, int tid, int sig)
{
    for (struct uthread *u = t->up->threads; u; u = u->next)
        if (u->tid == tid) {
            if (sig) {
                u->sigpend |= SIGB(sig);
                if (u->blocked_on && u->blocked_on != &u->kwq) waitq_wake_all(u->blocked_on);
                if (u->where != T_CPU0) sched_kick(u);
            }
            return 1;
        }
    return 0;
}

static long sys_tgkill(struct uthread *t, int tgid, int tid, int sig)
{
    if (sig < 0 || sig > 64) return -EINVAL;
    if ((tgid < 0 || tgid == proc_pid(t->p)) && find_thread_kill(t, tid, sig)) return 0;
    if (ptr_n && !FENCED(t)) {                          /* a debugger's: one thread of another process (ux_ptrace.c) */
        struct uthread *o = tid_find(tid);
        if (o && o->up != t->up && !o->dead && (tgid < 0 || tgid == proc_pid(o->p)) && (o->up->main != o || ptr_find(tid))) {
            ptr_thread_kill(o, sig);
            return 0;
        }
    }
    if (tgid >= 0 && tgid != tid) return -ESRCH;
    return proc_kill(tid, sig);
}

/* -------------------------------------------------------------- exit */
/* the process leaves the Linux layer: tell a vfork parent, drop the memory */
static void ux_release(struct uproc *up)
{
    struct uthread *vp = up->vfork_parent;
    if (vp) {
        vp->vfork_done = 1;
        vp->vfork_child = 0;
        waitq_wake_all(&vp->vfork_q);
        up->vfork_parent = 0;
    }
    if (up->mm) mm_put(up->mm);
    up->mm = 0;
}

static void insys_gone(int tid);
static void ux_thread_end(struct uthread *t)
{
    insys_gone(t->tid);
    ln_tc_drop(t);                                      /* smp-net 2 */
    struct uproc *up = t->up;
    struct proc *p = t->p;
    if (ptr_n && t != up->main) ptr_gone(t);            /* a traced thread ends: its tracer hears of it (ux_ptrace.c) */
    if (t->clear_tid && !up->exiting) {
        uint32_t z = 0;
        if (!ucopy_out(up->mm, t->clear_tid, &z, 4, 1)) {
            /* Linux wakes it as a shared futex.  A word in a page of the program's file has a shared key of its own (fkey):
             * musl's __thread_list_lock in a .bss that DeviOS's ld puts in .data's file-backed pages; pthread_join waits there
             * without FUTEX_PRIVATE and slept for ever when the thread ended while it waited.  Both keys, one each */
            uint64_t k;
            ux_futex_wake(up->mm, t->clear_tid, 1, 0xFFFFFFFFu);
            if (!ux_futex_shared_key(up->mm, t->clear_tid, &k)) ux_futex_wake(FSHARED, k, 1, 0xFFFFFFFFu);
        }
    }
    if (t->vfork_child) {
        t->vfork_child->vfork_parent = 0;
        t->vfork_child = 0;
    }
    if (t == up->main) {
        while (up->nthreads > 1) {
            if (!up->exiting && (*proc_sigpend_ptr(p) & (1u << SIGKILL))) {
                up->exiting = SIGKILL + 1;
                for (struct uthread *u = up->threads; u; u = u->next)
                    if (u != t) {
                        u->dead = 1;
                        if (u->blocked_on && u->blocked_on != &u->kwq) waitq_wake_all(u->blocked_on);
                        if (u->where != T_CPU0) sched_kick(u);
                    }
            }
            t->blocked_on = &up->exitq;
            waitq_wait_ms(&up->exitq, 100);
            t->blocked_on = 0;
        }
        if (ptr_n) ptr_gone(t);                         /* a tracee ends; a tracer ends: its tracees go on alone (ux_ptrace.c) */
        int st = up->exiting ? up->exiting - 1 : (t->exit_code & 0xFF) << 8;
        ux_release(up);
        ut_unlink(t);
        ut_free(t);
        proc_set_ux(p, 0);
        up_free(up);
        pdeath_send(proc_pid(p));                       /* PR_SET_PDEATHSIG */
        proc_finish_status(p, st);
    }
    ut_unlink(t);
    waitq_wake_all(&up->exitq);
    ut_free(t);
    task_exit(0);
    for (;;) { }
}

static void ux_group_exit(struct uthread *t, int wstatus)
{
    struct uproc *up = t->up;
    if (!up->exiting) {
        up->exiting = wstatus + 1;
        if (FENCED(t)) fence_ends(t, wstatus);
        else if (!strncmp(proc_name(t->p), "firefox", 7) || (wstatus & 0x7f))
            klog(KLOG_INFO, "linux: pid %d %s ends: %s %d", proc_pid(t->p), proc_name(t->p),
                 (wstatus & 0x7f) ? "signal" : "exit", (wstatus & 0x7f) ? wstatus & 0x7f : (wstatus >> 8) & 0xff);
    }
    for (struct uthread *u = up->threads; u; u = u->next)
        if (u != t) {
            u->dead = 1;
            if (u->blocked_on && u->blocked_on != &u->kwq) waitq_wake_all(u->blocked_on);
            if (u->where != T_CPU0) sched_kick(u);
        }
    ux_thread_end(t);
}

/* the OOM handler (oom_kill) is in swap.c; it walks this list
 * (ux_all; the core reads it through uxmod_ops.all) */

/* -------------------------------------------------------------- memory */
static uint64_t page_up(uint64_t v) { return (v + 0xFFF) & ~0xFFFull; }

static long sys_brk(struct uthread *t)
{
    struct mm *mm = t->up->mm;
    uint64_t want = UARG0(t);
    if (!want || want < mm->brk_start || want >= MMAP_TOP) return (long)mm->brk;
    uint64_t old = page_up(mm->brk), nw = page_up(want);
    if (nw > old) {
        kspin_lock(&mm->lock);
        int clash = 0;
        for (struct vma *v = mm->vmas; v; v = v->next)
            if (v->start < nw && v->end > old) { clash = 1; break; }
        kspin_unlock(&mm->lock);
        if (clash) return (long)mm->brk;
        if (mm_map(mm, old, nw - old, PROT_READ | PROT_WRITE, VM_HEAP)) return (long)mm->brk;
    } else if (nw < old) {
        mm_unmap(mm, nw, old - nw);
    }
    mm->brk = want;
    return (long)want;
}

/* -------------------------------------------------------------- the file page cache */
/* mmap of a file opened read-only no longer reads the whole range at once
 * (11 ms a call on the test laptop's disk, 16 s of CPU 0 in Firefox's start):
 * the pages are read on first touch, FC_CLUSTER at a time, into a cache that
 * every mapping of the same file shares (all of Firefox's processes map
 * libxul.so).  A private mapping copies a page on its first write (vm.c), a
 * shared one maps the cached page read-only.  The cache is keyed by the
 * file's mount, inode, size and mtime; a changed file gets a new one, and
 * one nobody maps is freed after FC_KEEP_MS (CPU 0's poller). */
#define FC_CLUSTER 64                          /* pages read per miss: 256 KiB */
#define VFILE_IO 2ull                          /* vm.c: "not read yet": it calls vm_vfile_fill */
extern int (*vm_vfile_fill)(struct vfile *f, uint64_t idx);
#define FC_KEEP_MS 30000
#define FC_MAX_PAGES (1ull << 18)              /* 1 GiB: bigger files have their own way (ux_bigmap.c) */
struct fcache {
    struct vfile vf;                           /* first: vm.c sees a struct vfile */
    int refs;                                  /* VMAs and the creator (atomic) */
    kspinlock lock;                            /* pages[] */
    struct fcache *next;
    struct pfile *pf;                          /* keeps the file open */
    uint32_t dev;
    uint64_t ino, size;
    int64_t mtime;
    uint64_t npages, nread;
    uint64_t *pages;                           /* frame of each page, 0 = not read yet */
    uint64_t idle_ms;                          /* when refs went to 0 */
    int stale;                                 /* the file changed: no new mappings */
    char name[64];                             /* the path's tail, for fault reports */
};
static struct fcache *fc_list;
static uint64_t fc_fills, fc_fill_us, fc_hits_new;
static uint64_t exc_changed;                   /* p1-exec-vfs: pages asked of a program's file that changed (since the start) */

static void fc_get(struct vfile *v) { __atomic_add_fetch(&((struct fcache *)v)->refs, 1, __ATOMIC_SEQ_CST); }
static void fc_put(struct vfile *v)
{
    struct fcache *c = (struct fcache *)v;
    if (__atomic_sub_fetch(&c->refs, 1, __ATOMIC_SEQ_CST) == 0) c->idle_ms = clock_ms();   /* the poller frees it */
}
static uint64_t fc_page(struct vfile *v, uint64_t idx, uint64_t *spare, int *nspare)
{
    (void)spare; (void)nspare;
    struct fcache *c = (struct fcache *)v;
    if (idx >= c->npages) return VFILE_EOF;
    kspin_lock(&c->lock);
    uint64_t pa = c->pages[idx];
    if (pa) pm_get(pa);
    kspin_unlock(&c->lock);
    return pa ? pa : VFILE_IO;
}
#include "ux_bigmap.c"                         /* files over FC_MAX_PAGES */
#include "ux_trace.c"                          /* /proc/calltrace */
/* read the cluster around idx (the pages not read yet); CPU 0, a task */
static int fc_fill(struct vfile *v, uint64_t idx)
{
    struct bigmap *big = big_of(v);
    if (big) return big_fill(big, idx);
    struct fcache *c = (struct fcache *)v;
    if (idx >= c->npages) return 0;
    uint64_t first = idx & ~(uint64_t)(FC_CLUSTER - 1), n = c->npages - first;
    if (n > FC_CLUSTER) n = FC_CLUSTER;
    while (n && c->pages[first]) { first++; n--; }           /* only what is missing (a racy look is fine) */
    while (n && c->pages[first + n - 1]) n--;
    if (!n) return 0;
    vfs_file *f = proc_pfile_vfs(c->pf);
    if (!f) return -EIO;
    uint8_t *buf = kmalloc((size_t)n * PAGE_SIZE);
    if (!buf) return -ENOMEM;
    uint64_t t0 = clock_us();
    ssize_t got = vfs_pread(f, buf, (size_t)n * PAGE_SIZE, first * PAGE_SIZE);
    if (got >= 0 && !fence_vouch(v)) got = -EIO;          /* another file has its place by now */
    if (got >= 0 && c->name[sizeof c->name - 1] == 1) {   /* p1-exec-vfs: a program's image (exc_cache): still that file? */
        struct vfs_stat st;
        if (vfs_fstat(f, &st) || st.ino != c->ino || st.size != c->size || st.mtime != c->mtime) {
            c->stale = 1;
            exc_changed++;
            got = -EIO;
        }
    }
    fc_fill_us += clock_us() - t0;
    fc_fills++;
    if (got < 0) { kmfree(buf); return (int)got; }
    int rc = 0;
    for (uint64_t i = 0; i < n; i++) {
        if (c->pages[first + i]) continue;
        uint64_t pa = pm_alloc(0, 1);                         /* zeroed: a short read leaves zeros */
        if (!pa) { rc = -ENOMEM; break; }
        if ((uint64_t)got > i * PAGE_SIZE) {
            uint64_t k = (uint64_t)got - i * PAGE_SIZE;
            memcpy((void *)(uintptr_t)pa, buf + i * PAGE_SIZE, k > PAGE_SIZE ? PAGE_SIZE : (size_t)k);
        }
        kspin_lock(&c->lock);
        if (!c->pages[first + i]) { pm_frame(pa)->va = clock_ms(); c->pages[first + i] = pa; pa = 0; c->nread++; }   /* va: when read (fc_trim) */
        kspin_unlock(&c->lock);
        if (pa) pm_free(pa);
    }
    kmfree(buf);
    return rc;
}
static const struct vfile_ops fc_vops = { fc_page, fc_get, fc_put };

/* the image of a program that execve copies (written just now, fenced, not on the root,
 * /proc/execmap 0).  Each segment's file pages are read at execve into frames of a struct ximg of its own, which no
 * other program shares and which never reads the file again (elf.c's xi_read), and mapped private as the page cache's
 * are: vm.c copies a page on its first write, and madvise(DONTNEED) gives the file's bytes again, as Linux does for a
 * program's segments (private file mappings).  Copied into anonymous memory as before, those pages came back as zeros:
 * Invalid character: '\0'"). */
struct ximg {
    struct vfile vf;                           /* first: vm.c sees a struct vfile */
    int refs;                                  /* the VMAs and the maker (atomic) */
    uint64_t first, npages;                    /* the file's pages [first, first + npages) */
    char name[48];                             /* the path's tail, for fault reports */
    uint64_t pages[];                          /* frame of each: the file's bytes, zeros past the segment's */
};
static uint64_t xi_page(struct vfile *v, uint64_t idx, uint64_t *spare, int *nspare)
{
    (void)spare; (void)nspare;
    struct ximg *x = (struct ximg *)v;
    if (idx < x->first || idx - x->first >= x->npages || !x->pages[idx - x->first]) return VFILE_EOF;
    pm_get(x->pages[idx - x->first]);
    return x->pages[idx - x->first];
}
static void xi_get(struct vfile *v) { __atomic_add_fetch(&((struct ximg *)v)->refs, 1, __ATOMIC_SEQ_CST); }
static void xi_put(struct vfile *v)
{
    struct ximg *x = (struct ximg *)v;
    if (__atomic_sub_fetch(&x->refs, 1, __ATOMIC_SEQ_CST)) return;
    for (uint64_t i = 0; i < x->npages; i++) if (x->pages[i]) pm_free(x->pages[i]);
    kmfree(x);
}
static const struct vfile_ops xi_vops = { xi_page, xi_get, xi_put };

/* posix_fadvise and readahead(2), for files on XFS: how the file is read goes to its read-ahead;
 * WILLNEED and readahead read up to 1 MiB (as Linux caps it) into XFS's cache */
static long sys_fadvise(int fd, int64_t off, int64_t len, int adv)
{
    struct vfs_stat st;
    long (*xa)(uint32_t, uint64_t, int) = (long (*)(uint32_t, uint64_t, int))mod_symbol("xfs_file_advise");
    long (*ea)(uint32_t, uint64_t, int) = (long (*)(uint32_t, uint64_t, int))mod_symbol("ext4_file_advise");   /* the same of ext4 */
    vfs_file *f = p_file(fd);
    if (!f) return proc_fd_kind(fd) ? -ESPIPE : -EBADF;
    if (len < 0 || off < 0 || adv < 0 || adv > 5) return -EINVAL;
    if ((!xa && !ea) || adv > 3 || vfs_fstat(f, &st) || !S_ISREG(st.mode)) return 0;
    struct pfile *pin = proc_fd_get(fd);                /* the reads below may sleep */
    if (((xa && !xa(st.dev, st.ino, adv)) || (ea && !ea(st.dev, st.ino, adv))) && adv == 3 && (uint64_t)off < st.size) {
        uint64_t left = st.size - (uint64_t)off;
        if (len && (uint64_t)len < left) left = (uint64_t)len;
        if (left > (1u << 20)) left = 1u << 20;
        char *b = kmalloc(65536);
        ssize_t r = 1;
        for (uint64_t c; b && left && r > 0; left -= c, off += (int64_t)c) {
            c = left < 65536 ? left : 65536;
            r = vfs_pread(f, b, (size_t)c, (uint64_t)off);
        }
        kmfree(b);
    }
    if (pin) proc_pfile_put(pin);
    return 0;
}

/* where addr is, for fault reports: "/usr/lib/libX.so+0x1dc03" (the file offset: what
 * objdump shows for most libraries) or "anon 7f..-7f.. r-x"; 0 = not mapped */
static int ux_where(struct mm *mm, uint64_t addr, char *b, size_t cap, int code)
{
    int l = 0;
    kspin_lock(&mm->lock);
    struct vma *v = mm_vma(mm, addr);
    int img = v && v->file && (v->file->ops == &fc_vops || v->file->ops == &xi_vops);
    if (v && code && (!(v->prot & PROT_EXEC) || !img)) v = 0;   /* code: a library's code only */
    if (v && img) {
        const char *nm = v->file->ops == &fc_vops ? ((struct fcache *)v->file)->name : ((struct ximg *)v->file)->name;
        l = ksnprintf(b, cap, "%s+0x%llx", nm[0] ? nm : "?",
                      (unsigned long long)(v->pgoff * PAGE_SIZE + (addr - v->start)));
    } else if (v)
        l = ksnprintf(b, cap, "%s %llx-%llx %c%c%c", v->file ? "memfd" : "anon", (unsigned long long)v->start,
                      (unsigned long long)v->end, v->prot & PROT_READ ? 'r' : '-', v->prot & PROT_WRITE ? 'w' : '-',
                      v->prot & PROT_EXEC ? 'x' : '-');
    kspin_unlock(&mm->lock);
    return l;
}
/* memory pressure (swap.c's reclaim, via vm.c): free up to `want` cached pages that no page
 * table maps any more (the cache holds the only reference) and that were read over 2 s ago (a page just
 * read for a fault is mapped next), so they are read again on the next touch; want 0 only counts.  *cached: the pages the cache holds afterwards.  CPU 0. */
extern const struct vfile_ops *vm_vfile_clean;
extern uint64_t (*vm_vfile_trim)(uint64_t want, uint64_t *cached);
static uint64_t fc_trim(uint64_t want, uint64_t *cached)
{
    uint64_t freed = 0, have = 0, now = clock_ms();
    /* XFS's cache first (what it holds is on the disk and nobody maps it) */
    long (*xt)(uint64_t, uint64_t *) = (long (*)(uint64_t, uint64_t *))mod_symbol("xfs_cache_trim");
    if (xt) freed = (uint64_t)xt(want, &have);
    if ((xt = (long (*)(uint64_t, uint64_t *))mod_symbol("ext4_cache_trim"))) {       /* ext4's */
        uint64_t h = 0;
        freed += (uint64_t)xt(want > freed ? want - freed : 0, &h);
        have += h;
    }
    freed += big_trim(want > freed ? want - freed : 0, &have);
    for (struct fcache *c = fc_list; c; c = c->next) {
        for (uint64_t i = 0; i < c->npages; i++) {
            if (!c->pages[i]) continue;
            if (freed < want) {
                kspin_lock(&c->lock);
                uint64_t pa = c->pages[i];
                struct frame *f = pa ? pm_frame(pa) : 0;
                if (f && f->ref == 1 && now - f->va >= 2000) c->pages[i] = 0;   /* not one a fault is about to map */
                else pa = 0;
                kspin_unlock(&c->lock);
                if (pa) { pm_free(pa); freed++; continue; }
            }
            have++;
        }
    }
    if (cached) *cached = have;
    return freed;
}

static void fc_free(struct fcache *c)
{
    for (uint64_t i = 0; i < c->npages; i++) if (c->pages[i]) pm_free(c->pages[i]);
    kmfree(c->pages);
    fence_forget(0, &c->vf);
    proc_pfile_put(c->pf);
    kmfree(c);
}
/* the poller: caches nobody has mapped for FC_KEEP_MS go (stale ones at once) */
static int fc_reap(void *arg)
{
    (void)arg;
    static uint64_t next;
    uint64_t now = clock_ms();
    if (now < next) return 0;
    next = now + 1000;
    for (struct fcache **pp = &fc_list; *pp; ) {
        struct fcache *c = *pp;
        if (__atomic_load_n(&c->refs, __ATOMIC_SEQ_CST) == 0 && (c->stale || now - c->idle_ms >= FC_KEEP_MS)) {
            *pp = c->next;
            fc_free(c);
        } else pp = &c->next;
    }
    return 0;
}
/* the cache of fd's file with one reference, or 0 (not a plain file, too big: copy it) */
static struct vfile *fc_open(int fd, vfs_file *f)
{
    static int on = -1;
    if (on < 0) on = (int)kcmdline_int("linux.fcache", 1);
    if (!on) return 0;
    struct vfs_stat st;
    if (vfs_fstat(f, &st) || !S_ISREG(st.mode) || !st.size) return 0;
    uint64_t np = (st.size + PAGE_SIZE - 1) / PAGE_SIZE;
    if (np > FC_MAX_PAGES) return 0;
again:
    for (struct fcache *c = fc_list; c; c = c->next) {
        if (c->stale || c->dev != st.dev || c->ino != st.ino) continue;
        if (c->size != st.size || c->mtime != st.mtime) { c->stale = 1; continue; }
        if (!fence_shares(&c->vf)) continue;
        fc_get(&c->vf);
        if (!fence_vouch(&c->vf)) { c->stale = 1; fc_put(&c->vf); goto again; }     /* a fenced program's file that is gone, not this one */
        fc_hits_new++;
        return &c->vf;
    }
    struct fcache *c = kzalloc(sizeof *c);
    if (!c) return 0;
    c->pages = kzalloc(np * sizeof c->pages[0]);
    c->pf = proc_fd_get(fd);
    if (!c->pages || !c->pf) { if (c->pf) proc_pfile_put(c->pf); kmfree(c->pages); kmfree(c); return 0; }
    c->vf.ops = &fc_vops;
    c->refs = 1;
    {
        char pb[256];
        if (!proc_fd_path(fd, pb, sizeof pb)) {
            size_t pl = strlen(pb);
            strlcpy(c->name, pl < sizeof c->name ? pb : pb + pl - (sizeof c->name - 1), sizeof c->name);
        }
    }
    c->dev = st.dev;
    c->ino = st.ino;
    c->size = st.size;
    c->mtime = st.mtime;
    c->npages = np;
    c->next = fc_list;
    fc_list = c;
    return &c->vf;
}

/* p1-exec-vfs: programs' images from the page cache.  execve copied every byte of a program's segments
 * into the new address space, with the kernel's lock: 2.6 MB for bash, 4 MB took 2.6 ms of CPU and 13-19 ms of wall
 * time (a task_yield every 16 KiB), and the interpreter (ld-musl, ld-linux) the same again.  Now elf.c maps them from
 * a struct fcache of their own, private (vm.c copies a page on its first write), as ld.so's mmap of a library:
 *  - the cache is made by execve itself and only for a file whose mtime is EXC_SETTLE_S or more in the past, so every
 *    page in it was read after the last write of that second; with the key (mount, inode, size, mtime) a file that
 *    changed later is a new cache.  A file younger than that (cc -o t; ./t) is copied as before;
 *  - all its segments' pages are read in at execve (exc_fill) and kept while the cache is in exc_tab, so a running
 *    program never reads the file again unless memory ran short (fc_trim frees pages nobody maps);
 *  - a page read again later checks first that the file is still the one of the key (fc_fill, EXC_MARK): a file
 *    written in place or removed meanwhile gives SIGBUS, never another file's bytes;
 *  - exc_tab keeps a reference to the last EXC_N programs' caches (bash, dvsh, ld-musl ...) so they stay when no
 *    program runs them for a while (fc_reap frees caches nobody holds after 30 s);
 *  - fenced programs, /proc/execmap 0 (or linux.execmap=0), a file over 1 GiB or no free fd: copied as before;
 *  - so is a program that is not on the root's file system: a kept cache keeps its file open, and its drive (a USB
 *    stick, another system's drive, the one dv-install writes) could not be unmounted (EBUSY) until 32 other programs
 *    ran; FAT's times are also too coarse for the key. */
#define EXC_N        32
#define EXC_SETTLE_S 2
#define EXC_MARK(c)  ((c)->name[sizeof (c)->name - 1])     /* 1: made by execve (fc_open's names end before this byte) */
struct exc_ent { struct fcache *c; uint32_t dev; uint64_t ino, size; int64_t mtime; uint64_t used_ms; };
static struct exc_ent exc_tab[EXC_N];
uint64_t task_cpu_self_us(void);                            /* task.c */
static int exc_on = -1;                                     /* /proc/execmap */
/* /proc/cpustat's execve line since the last read: calls, CPU us per phase; how the images came */
enum { EXP_ARGS, EXP_KIND, EXP_OPEN, EXP_CACHE, EXP_FILL, EXP_MAP, EXP_COPY, EXP_STACK, EXP_DROP, EXP_RESET, EXP_N };
static const char *const exp_name[EXP_N] = { "args", "kind", "open", "cache", "fill", "map", "copy", "stack", "drop", "reset" };
static uint64_t exp_us[EXP_N], exp_calls, exp_imgs[6];      /* imgs: cached, new, copied young, copied off/fenced, copied other, refused */
static void exp_add(int ph, uint64_t *t)
{
    uint64_t n = task_cpu_self_us();
    exp_us[ph] += n - *t;
    *t = n;
}
static int exc_wanted(void)
{
    if (exc_on < 0) exc_on = kcmdline_int("linux.execmap", 1) != 0;
    if (!exc_on || fence_hides()) { exp_imgs[3]++; return 0; }
    return 1;
}
/* the cache of the program file pf/f (opened by elf_open), with one reference for the caller; 0: copy it */
static struct fcache *exc_cache(struct pfile *pf, vfs_file *f, const char *path)
{
    struct vfs_stat st;
    if (vfs_fstat(f, &st) || !S_ISREG(st.mode) || !st.size || (st.size + PAGE_SIZE - 1) / PAGE_SIZE > FC_MAX_PAGES) {
        exp_imgs[4]++;
        return 0;
    }
    int64_t age = clock_time() - st.mtime;
    if (age < EXC_SETTLE_S) { exp_imgs[2]++; return 0; }    /* written just now (or the clock went back): copied */
    struct vfs_stat rs;                                     /* the root's programs only (above); before the look, so */
    struct vfs_statfs rf;                                   /* that nothing waits between the look and the change; and */
    if (vfs_stat("/", &rs) || rs.dev != st.dev ||           /* only an ext4 root: XFS here keeps no orphans, so a program */
        vfs_statfs("/", &rf) || strcmp(rf.fstype, "ext4")) { /* renamed over by an update would lose its dropped pages */
        exp_imgs[4]++;
        return 0;
    }
    struct exc_ent *e = 0, *lru = &exc_tab[0];
    for (int i = 0; i < EXC_N; i++) {
        struct exc_ent *x = &exc_tab[i];
        if (!x->c) { if (lru->c) lru = x; continue; }
        if (x->dev == st.dev && x->ino == st.ino) {
            if (x->size == st.size && x->mtime == st.mtime && !x->c->stale) { e = x; break; }
            x->c->stale = 1;                                /* changed: nobody new maps the old one */
            fc_put(&x->c->vf);
            x->c = 0;
            lru = x;
            continue;
        }
        if (lru->c && x->used_ms < lru->used_ms) lru = x;
    }
    if (e) {
        e->used_ms = clock_ms();
        fc_get(&e->c->vf);
        exp_imgs[0]++;
        return e->c;
    }
    uint64_t np = (st.size + PAGE_SIZE - 1) / PAGE_SIZE;
    struct fcache *c = kzalloc(sizeof *c);
    if (!c) return 0;
    c->pages = kzalloc(np * sizeof c->pages[0]);
    if (!c->pages) { kmfree(c); return 0; }
    proc_pfile_get(pf);
    c->pf = pf;
    c->vf.ops = &fc_vops;
    c->refs = 2;                                            /* exc_tab's and the caller's */
    size_t pl = strlen(path), room = sizeof c->name - 2;
    strlcpy(c->name, pl <= room ? path : path + pl - room, room + 1);
    EXC_MARK(c) = 1;
    c->dev = st.dev;
    c->ino = st.ino;
    c->size = st.size;
    c->mtime = st.mtime;
    c->npages = np;
    c->next = fc_list;
    fc_list = c;
    if (lru->c) fc_put(&lru->c->vf);                        /* the one used longest ago makes room */
    lru->c = c;
    lru->dev = st.dev;
    lru->ino = st.ino;
    lru->size = st.size;
    lru->mtime = st.mtime;
    lru->used_ms = clock_ms();
    exp_imgs[1]++;
    return c;
}
/* pages [from, to] of c read in (those missing), a cluster at a time; 0 or -errno */
static int exc_fill(struct fcache *c, uint64_t from, uint64_t to)
{
    if (to >= c->npages) to = c->npages - 1;
    for (uint64_t i = from; i <= to; ) {
        if (c->pages[i]) { i++; continue; }                 /* a racy look: fc_fill looks again */
        int r = fc_fill(&c->vf, i);
        if (r) return r;
        if (!c->pages[i]) return -EIO;
        i = (i & ~(uint64_t)(FC_CLUSTER - 1)) + FC_CLUSTER;
        task_yield();                                       /* a slow disk must not stop the desktop */
    }
    return 0;
}
static int exp_text(char *b, size_t cap)
{
    int l = ksnprintf(b, cap, "execve since the last read: %llu images, cpu-ms", (unsigned long long)exp_calls);
    for (int i = 0; i < EXP_N; i++) l += ksnprintf(b + l, cap - (size_t)l, " %s %llu.%llu", exp_name[i],
                                                   (unsigned long long)(exp_us[i] / 1000), (unsigned long long)(exp_us[i] % 1000 / 100));
    int cached = 0;
    for (int i = 0; i < EXC_N; i++) cached += exc_tab[i].c != 0;
    l += ksnprintf(b + l, cap - (size_t)l, "; from the cache %llu (new %llu), copied %llu (young %llu, off or fenced %llu, other %llu); "
                   "kept %d, changed under a program %llu\n", (unsigned long long)exp_imgs[0], (unsigned long long)exp_imgs[1],
                   (unsigned long long)(exp_imgs[2] + exp_imgs[3] + exp_imgs[4]), (unsigned long long)exp_imgs[2],
                   (unsigned long long)exp_imgs[3], (unsigned long long)exp_imgs[4], cached, (unsigned long long)exc_changed);
    memset(exp_us, 0, sizeof exp_us);
    memset(exp_imgs, 0, sizeof exp_imgs);
    exp_calls = 0;
    return l;
}
/* /proc/execmap: 1 programs' images from the page cache, 0 copied (as before); read: the state */
static ssize_t exm_read(void *ctx, void *buf, size_t n, uint64_t off, int f)
{
    char b[4];
    (void)ctx; (void)f;
    if (exc_on < 0) exc_on = kcmdline_int("linux.execmap", 1) != 0;
    size_t l = (size_t)ksnprintf(b, sizeof b, "%d\n", exc_on);
    size_t r = off < l ? (l - off < n ? l - (size_t)off : n) : 0;
    if (r) memcpy(buf, b + off, r);
    return (ssize_t)r;
}
static ssize_t exm_write(void *ctx, const void *buf, size_t n, uint64_t off, int f)
{
    const char *c = buf;
    (void)ctx; (void)off; (void)f;
    if (!n || (c[0] != '0' && c[0] != '1') || (n > 1 && c[1] != '\n')) return -EINVAL;
    exc_on = c[0] - '0';
    if (!exc_on)                                            /* the kept caches go (running programs keep theirs) */
        for (int i = 0; i < EXC_N; i++) if (exc_tab[i].c) { fc_put(&exc_tab[i].c->vf); exc_tab[i].c = 0; }
    klog(KLOG_INFO, "linux: programs' images %s", exc_on ? "from the page cache" : "copied at each start");
    return (ssize_t)n;
}
static const struct vfs_node_ops exm_ops = { .read = exm_read, .write = exm_write };

/* writable shared file mappings (Java's MappedByteBuffer).  The file's pages are read when it is first
 * mapped, one set per file, so every mapping of it in every program shares them.  They go back to the file on msync,
 * before a read of the file, once a second and when the last mapping goes.  Which pages were written: their checksum
 * changed (the page tables' dirty bits are not kept).  wine-files: write(2) and pwrite(2) to the file go into these
 * pages too (sm_absorb), so a mapping sees them as on Linux. */
#define SM_MAX_PAGES (256ull << 8)                  /* 256 MiB a file; a bigger one gets a private copy */
struct smap {
    struct vfile vf;                                /* first: vm.c sees a struct vfile */
    int refs;                                       /* atomic: VMAs + flushes under way */
    kspinlock lock;
    struct pfile *pf;
    uint64_t dev, ino, npages, *pages, *sum;
    struct smap *next;
};
static struct smap *sm_list;                        /* CPU 0's */
static void sm_get(struct vfile *v) { __atomic_add_fetch(&((struct smap *)v)->refs, 1, __ATOMIC_SEQ_CST); }
static void sm_put(struct vfile *v) { __atomic_sub_fetch(&((struct smap *)v)->refs, 1, __ATOMIC_SEQ_CST); }   /* the poller frees it */
static int vfile_fill(struct vfile *v, uint64_t idx);
static uint64_t sm_page(struct vfile *v, uint64_t idx, uint64_t *spare, int *nspare)
{
    (void)spare; (void)nspare;
    struct smap *m = (struct smap *)v;
    kspin_lock(&m->lock);
    uint64_t pa = idx < m->npages ? m->pages[idx] : 0;
    if (pa) pm_get(pa);
    kspin_unlock(&m->lock);
    /* mmap-grow: past the pages read so far, sm_fill looks; only when vm.c's hook is this version's (vfile_fill knows these
     * pages; an older one's fc_fill would take them for the page cache's, between a swap and ux_init or after a rollback) */
    return pa ? pa : idx < SM_MAX_PAGES && vm_vfile_fill == vfile_fill ? VFILE_IO : VFILE_EOF;
}
static const struct vfile_ops sm_vops = { sm_page, sm_get, sm_put };
static uint64_t sm_sum(const void *p)
{
    const uint64_t *w = p;
    uint64_t h = 0x9E3779B97F4A7C15ull;
    for (int i = 0; i < 512; i++) h = ((h << 5 | h >> 59) ^ w[i]) * 0x100000001B3ull;
    return h;
}
/* the changed pages into the file; the caller holds a reference */
/* sweep3: the file's size is asked for only when a page changed.  sm_poll flushes every shared mapping each second from the
 * main loop, and the fstat waited for the file system's lock whenever a task held it: "the main loop waited 123 ms for a
 * disk lock in ... */
static int sm_flush(struct smap *m)
{
    vfs_file *f = proc_pfile_vfs(m->pf);
    struct vfs_stat st;
    int have_st = 0;
    uint8_t *b = f ? kmalloc(PAGE_SIZE) : 0;
    if (!b) return -EIO;
    int rc = 0;
    /* mmap-grow: the page and its checksum under the lock, as the lists may be longer ones (sm_grow) after a wait for the disk */
    for (uint64_t i = 0; ; i++) {
        kspin_lock(&m->lock);
        uint64_t pa = i < m->npages ? m->pages[i] : 0, was = pa ? m->sum[i] : 0;
        kspin_unlock(&m->lock);
        if (!pa) break;
        memcpy(b, (const void *)(uintptr_t)pa, PAGE_SIZE);
        uint64_t h = sm_sum(b);
        if (h == was) continue;
        if (!have_st) {
            if (vfs_fstat(f, &st)) { rc = -EIO; break; }
            have_st = 1;
        }
        if (i * PAGE_SIZE >= st.size) break;
        uint64_t left = st.size - i * PAGE_SIZE;
        kspin_lock(&m->lock);
        m->sum[i] = h;                              /* first: a second flush meanwhile need not write it too */
        kspin_unlock(&m->lock);
        size_t n = left < PAGE_SIZE ? (size_t)left : PAGE_SIZE;
        if (!fence_vouch(&m->vf)) { rc = -EIO; break; }     /* another file has its place by now */
        ssize_t w = vfs_pwrite(f, b, n, i * PAGE_SIZE);
        if (w != (ssize_t)n) {
            kspin_lock(&m->lock);
            m->sum[i] = was;
            kspin_unlock(&m->lock);
            rc = w < 0 ? (int)w : -EIO;
            break;
        }
    }
    kmfree(b);
    return rc;
}
static struct smap *sm_find(vfs_file *f)            /* with a reference */
{
    struct vfs_stat st;
    if (!sm_list || !f || vfs_fstat(f, &st) || !S_ISREG(st.mode)) return 0;
again:
    for (struct smap *m = sm_list; m; m = m->next) {
        if (m->dev != st.dev || m->ino != st.ino || !fence_shares(&m->vf)) continue;
        sm_get(&m->vf);
        if (fence_vouch(&m->vf)) return m;
        m->ino = 0;                                 /* a fenced program's file that is gone, not this one */
        sm_put(&m->vf);
        goto again;
    }
    return 0;
}
static void sm_sync_file(vfs_file *f)
{
    struct smap *m = sm_find(f);
    if (m) { sm_flush(m); sm_put(&m->vf); }
}
/* wine-files: n bytes that write(2)/pwrite(2) put at off of m's file go into its shared pages as well, so every mapping
 * of the file sees them (MAP_SHARED, and MAP_PRIVATE until its first write), as Linux's page cache does.  Wine's server
 * writes files with pwrite while its clients have them mapped.  Before the file: a flush during the write (the write may
 * wait for the disk) then writes the page with these bytes, never without them.  A page nobody changed through a
 * mapping stays clean (its checksum moves with it), so the flush does not write it again; one with stores of a mapping
 * that are not written back yet, or one stored into meanwhile (another CPU), keeps its old checksum and is written back
 * whole, these bytes included.  Bytes past the shared pages: not here yet (sm_grow reads them from the file when a
 * mapping reaches them: sm_open, sm_fill).  m: sm_find's, with its reference.  CPU 0 */
static void sm_absorb(struct smap *m, uint64_t off, const uint8_t *src, size_t n)
{
    uint8_t *b = n ? kmalloc(PAGE_SIZE) : 0;
    if (!b) return;
    while (n) {
        uint64_t i = off >> 12;
        size_t in = (size_t)(off & 0xFFF), c = PAGE_SIZE - in < n ? PAGE_SIZE - in : n;
        kspin_lock(&m->lock);
        uint64_t pa = i < m->npages ? m->pages[i] : 0;          /* stays while m has a reference (sm_open only adds) */
        kspin_unlock(&m->lock);
        if (!pa) break;
        uint8_t *pg = (uint8_t *)(uintptr_t)pa;
        memcpy(b, pg, PAGE_SIZE);
        uint64_t was = sm_sum(b);
        memcpy(b + in, src, c);
        uint64_t now = sm_sum(b);
        memcpy(pg + in, src, c);
        int alone = sm_sum(pg) == now;                          /* no store of a mapping came in between */
        kspin_lock(&m->lock);
        if (alone && i < m->npages && m->sum[i] == was) m->sum[i] = now;
        kspin_unlock(&m->lock);
        off += c;
        src += c;
        n -= c;
    }
    kmfree(b);
}
/* the part of an absorbed write that did not reach the file: the pages get the file's bytes back (zeros past its end).
 * Read through the pages' own file (opened for reading and writing by whoever mapped it shared): the writer's may be
 * write-only, and its read failed, so the bytes of the failed write stayed in the pages, counted as written */
static void sm_unabsorb(struct smap *m, vfs_file *f, uint64_t off, size_t n)
{
    vfs_file *rf = proc_pfile_vfs(m->pf);
    if (!rf) rf = f;
    uint8_t *b = n ? kmalloc(n) : 0;
    if (!b) return;
    ssize_t r = rf ? vfs_pread(rf, b, n, off) : -EIO;
    if (r >= 0) {
        if ((size_t)r < n) memset(b + r, 0, n - (size_t)r);
        sm_absorb(m, off, b, n);
    }
    kmfree(b);
}
/* wine-files (review): which shared pages a write or an mmap may be for, without a vfs_fstat each time (it takes the file
 * system's lock, and SQLite's WAL index files, mapped MAP_SHARED, keep sm_list from being empty on most desktops): the
 * paths each file was mapped by, as hashes.  A write or mmap through a descriptor of another path (a link to the same
 * file) does not meet the shared pages, as before.  sm_all_named: every smap has a row (sm_poll looks once a second; 0
 * after a swap, as the table starts empty: then every write asks vfs_fstat as before).  File level: linux.ko adopts
 * them by name */
#define SM_NAMES 64
static struct { struct smap *m; uint64_t h; } sm_names[SM_NAMES];
static int sm_all_named;
static uint64_t sm_path_hash(int fd)
{
    char p[VFS_PATH_MAX];
    if (proc_fd_path(fd, p, sizeof p)) return 0;
    uint64_t h = 0xcbf29ce484222325ull;
    for (const char *q = p; *q; q++) h = (h ^ (uint8_t)*q) * 0x100000001b3ull;
    return h | 1;                                   /* 0: no path */
}
static void sm_note(struct smap *m, int fd)
{
    uint64_t h = sm_path_hash(fd);
    int free_i = -1;
    for (int i = 0; i < SM_NAMES; i++) {
        if (sm_names[i].m == m && sm_names[i].h == h) return;
        if (!sm_names[i].m && free_i < 0) free_i = i;
    }
    if (h && free_i >= 0) { sm_names[free_i].m = m; sm_names[free_i].h = h; }
    else sm_all_named = 0;
}
static void sm_forget(struct smap *m)
{
    for (int i = 0; i < SM_NAMES; i++) if (sm_names[i].m == m) sm_names[i].m = 0;
}
static void sm_count_named(void)                    /* sm_poll */
{
    int all = 1;
    for (struct smap *m = sm_list; m && all; m = m->next) {
        int has = 0;
        for (int i = 0; i < SM_NAMES && !has; i++) has = sm_names[i].m == m;
        all = has;
    }
    sm_all_named = all;
}
/* the shared pages of fd's file (a write to it has to reach them, a new mapping of it shares them), with a reference, or 0 */
static struct smap *sm_for_fd(int fd, vfs_file *f)
{
    if (!sm_list || !f) return 0;
    int maybe = !sm_all_named;
    if (!maybe) {
        uint64_t h = sm_path_hash(fd);
        for (int i = 0; i < SM_NAMES && !maybe; i++) maybe = sm_names[i].m && sm_names[i].h == h;
    }
    return maybe ? sm_find(f) : 0;
}
/* ftruncate(fd) made the file shorter (old -> len): its shared pages read zeros past the new end, as Linux's page cache
 * (a file that grows again shows zeros there, through the mappings too).  CPU 0 */
static void sm_truncated(int fd, vfs_file *f, uint64_t old, uint64_t len)
{
    struct smap *m = len < old ? sm_for_fd(fd, f) : 0;
    uint8_t *z = m ? kzalloc(PAGE_SIZE) : 0;
    if (z) {
        uint64_t end = old < m->npages * PAGE_SIZE ? old : m->npages * PAGE_SIZE;
        for (uint64_t at = len; at < end; ) {
            size_t c = PAGE_SIZE - (size_t)(at & 0xFFF);
            if (c > end - at) c = (size_t)(end - at);
            sm_absorb(m, at, z, c);
            at += c;
        }
    }
    kmfree(z);
    if (m) sm_put(&m->vf);
}
/* where write(fd) puts its next byte: the end with O_APPEND, else the file's place */
static uint64_t sm_place(int fd, vfs_file *f)
{
    struct vfs_stat st;
    if (proc_fd_getflags(fd) & O_APPEND) return !vfs_fstat(f, &st) ? st.size : 0;
    int64_t p = vfs_seek(f, 0, SEEK_CUR);
    return p > 0 ? (uint64_t)p : 0;
}
static long sm_msync(struct mm *mm, uint64_t a, uint64_t len)
{
    long rc = 0;
    uint64_t end = a + page_up(len);
    if ((a & 0xFFF) || end < a) return -EINVAL;
    while (a < end && sm_list) {
        kspin_lock(&mm->lock);
        struct vma *v = mm_vma(mm, a);
        struct smap *m = v && v->file && v->file->ops == &sm_vops ? (struct smap *)v->file : 0;
        uint64_t to = v ? v->end : end;
        if (m) sm_get(&m->vf);
        kspin_unlock(&mm->lock);
        if (m) { int r = sm_flush(m); if (r) rc = r; sm_put(&m->vf); }
        a = to;
    }
    return rc;
}
static void sm_note(struct smap *m, int fd);
/* m's pages up to np, the missing ones read from f (the file grew, or m is new).  The lists are swapped under m's lock: sm_page,
 * sm_absorb and sm_flush look at them there; a page stays where it is.  0; -EAGAIN another task made them longer while this one
 * read; -ENOMEM, -EIO.  CPU 0 */
static int sm_grow(struct smap *m, vfs_file *f, uint64_t np)
{
    uint64_t have = m->npages, i = have;
    if (have >= np) return 0;
    uint64_t *pg = kzalloc(np * sizeof *pg), *sum = kzalloc(np * sizeof *sum);
    int rc = pg && sum ? 0 : -ENOMEM;
    for (; !rc && i < np; i++) {
        pg[i] = pm_alloc(0, 1);                     /* zeroed: past the end of the file stays zero */
        if (!pg[i]) { rc = -ENOMEM; break; }
        if (vfs_pread(f, (void *)(uintptr_t)pg[i], PAGE_SIZE, i * PAGE_SIZE) < 0) { rc = -EIO; i++; break; }
        sum[i] = sm_sum((void *)(uintptr_t)pg[i]);
    }
    kspin_lock(&m->lock);
    if (!rc && m->npages != have) rc = -EAGAIN;     /* another task did the same while this one read */
    uint64_t *op = m->pages, *os = m->sum;
    if (!rc) {
        if (have) { memcpy(pg, op, have * sizeof *pg); memcpy(sum, os, have * sizeof *sum); }
        m->pages = pg;
        m->sum = sum;
        m->npages = np;
    }
    kspin_unlock(&m->lock);
    if (rc) {
        for (uint64_t k = have; pg && k < i; k++) if (pg[k]) pm_free(pg[k]);
        kmfree(pg);
        kmfree(sum);
        return rc;
    }
    kmfree(op);
    kmfree(os);
    return 0;
}
/* the shared pages of fd's file, with a reference; 0: not a plain file, too big, no memory */
static struct vfile *sm_open(int fd, vfs_file *f)
{
    struct vfs_stat st;
    if (vfs_fstat(f, &st) || !S_ISREG(st.mode) || !st.size) return 0;
    uint64_t np = (st.size + PAGE_SIZE - 1) / PAGE_SIZE;
    if (np > SM_MAX_PAGES) return 0;
    struct smap *m = sm_find(f);
    if (!m && (proc_fd_getflags(fd) & 3) != O_RDWR) return 0;  /* wine-files: a read-only mapping only joins pages there
                                                     * are; the pages' own file has to take sm_flush's writes */
    if (m) sm_note(m, fd);                          /* wine-files: the paths it is mapped by (sm_for_fd) */
    if (m && m->npages >= np) return &m->vf;
    if (m) {                                        /* the file grew: read what is missing */
        int r = sm_grow(m, f, np);
        if (!r || (r == -EAGAIN && m->npages >= np)) return &m->vf;
        sm_put(&m->vf);
        return 0;
    }
    m = kzalloc(sizeof *m);                         /* new here */
    if (!m) return 0;
    m->vf.ops = &sm_vops;
    m->refs = 1;
    m->dev = st.dev;
    m->ino = st.ino;
    m->pf = proc_fd_get(fd);
    int ok = m->pf && !sm_grow(m, f, np);
    if (ok) {
        struct smap *o = sm_find(f);                /* another task did the same while this one read */
        if (o) { sm_put(&o->vf); ok = 0; }
    }
    if (!ok) {
        for (uint64_t k = 0; k < m->npages; k++) pm_free(m->pages[k]);
        kmfree(m->pages);
        kmfree(m->sum);
        if (m->pf) proc_pfile_put(m->pf);
        kmfree(m);
        return 0;
    }
    m->next = sm_list;
    sm_list = m;
    sm_note(m, fd);
    return &m->vf;
}
/* mmap-grow: a shared mapping's page past the pages read so far (sm_page said VFILE_IO; vm.c calls this with no lock
 * held, then tries the fault again).  The file grew since they were read (write, pwrite, ftruncate, fallocate) and the mapping
 * reaches there: made longer with mremap (SQLite with PRAGMA mmap_size: unixRemapfile), or made past the end of the file.  As in
 * Linux's page cache, what the file has now is there; past its end SIGBUS (any error here gives SIGBUS).  Before, sm_page said
 * "past the end" for every page sm_open had not read: SQLite died with SIGBUS when its database grew.  CPU 0, a task */
static int sm_fill(struct smap *m, uint64_t idx)
{
    vfs_file *f = proc_pfile_vfs(m->pf);
    struct vfs_stat st;
    if (!f || vfs_fstat(f, &st)) return -EIO;
    uint64_t np = (st.size + PAGE_SIZE - 1) / PAGE_SIZE;
    if (np > SM_MAX_PAGES) np = SM_MAX_PAGES;
    if (idx >= np) return -ENXIO;                   /* past the end of the file: SIGBUS */
    if (!fence_vouch(&m->vf)) return -EIO;          /* another file has its place by now */
    int r = sm_grow(m, f, np);
    return r == -EAGAIN ? 0 : r;                    /* another task read them meanwhile: the fault looks again */
}
/* the poller */
static int sm_poll(void *arg)
{
    (void)arg;
    static uint64_t next;
    uint64_t now = clock_ms();
    int all = now >= next;
    if (all) next = now + 1000;
    if (all) sm_count_named();
    for (struct smap **pp = &sm_list; *pp; ) {
        struct smap *m = *pp;
        int gone = __atomic_load_n(&m->refs, __ATOMIC_SEQ_CST) == 0;
        if (all || gone) { sm_get(&m->vf); sm_flush(m); sm_put(&m->vf); }
        if (*pp != m) break;                        /* the list changed meanwhile: next time */
        if (gone && __atomic_load_n(&m->refs, __ATOMIC_SEQ_CST) == 0) {
            *pp = m->next;
            sm_forget(m);
            for (uint64_t i = 0; i < m->npages; i++) pm_free(m->pages[i]);
            kmfree(m->pages);
            kmfree(m->sum);
            fence_forget(0, &m->vf);
            proc_pfile_put(m->pf);
            kmfree(m);
        } else pp = &m->next;
    }
    return 0;
}

int ux_wstat_text(char *b, size_t cap);     /* linux_fs.c */
int wl_stats_text(char *b, int cap) __attribute__((weak));   /* wl_server.c */
static int fc_text(char *b, size_t cap)
{
    uint64_t files = 0, pages = 0, mapped = 0;
    for (struct fcache *c = fc_list; c; c = c->next) {
        files++;
        pages += c->nread;
        if (c->refs > 0) mapped++;
    }
    return ksnprintf(b, cap, "fcache: %llu files (%llu mapped), %llu MiB read, %llu reads %llu ms, %llu reuses\n",
                     (unsigned long long)files, (unsigned long long)mapped, (unsigned long long)(pages >> 8),
                     (unsigned long long)fc_fills, (unsigned long long)(fc_fill_us / 1000), (unsigned long long)fc_hits_new);
}

/* where a new mapping of len bytes goes: at hint if that is free, else the highest free range, in one pass
 * over the mappings.  The core's own search (find_free_locked) finds the same place, but starts at the list's head again
 * for each mapping in its way: 0.8 to 2.7 ms a call in Firefox's main process, with the kernel lock held.  The answer is
 * a hint for mm_reserve or mm_find_free, which look again; 0: no idea, they search */
static uint64_t free_hint(struct mm *mm, uint64_t len, uint64_t hint)
{
    kspin_lock(&mm->lock);
    uint64_t lo = mm->brk + (1ull << 30), top = mm->mmap_top, best = 0;
    int clash = !hint || (hint & 0xFFF) || hint < USER_MIN || len > USER_TOP || hint > USER_TOP - len;
    for (struct vma *v = mm->vmas; v; v = v->next) {
        if (hint && v->start < hint + len && v->end > hint) clash = 1;
        uint64_t e = v->start < top ? v->start : top;
        if (e > lo && e - lo >= len) best = e - len;
        if (v->end > lo) lo = v->end;
    }
    if (top > lo && top - lo >= len) best = top - len;
    kspin_unlock(&mm->lock);
    return clash ? best : hint;
}

static long sys_mmap_body(struct uthread *t, int ap, uint64_t *resv)
{
    struct mm *mm = t->up->mm;
    uint64_t addr = UARG0(t), len = UARG1(t), off = UARG5(t);
    uint32_t prot = (uint32_t)UARG2(t) & 7, flags = (uint32_t)UARG3(t);
    int fd = (int)UARG4(t);
    int anon = (flags & MAP_ANONYMOUS) != 0;
    if (!anon && ap) return NEED;
    if (!len || (off & 0xFFF)) return -EINVAL;
    len = page_up(len);
    if (!len || len > USER_TOP) return -ENOMEM;
    if (flags & (MAP_FIXED | MAP_FIXED_NOREPLACE)) {
        if (addr & 0xFFF || addr < USER_MIN || addr + len > USER_TOP || addr + len < addr) return -EINVAL;
        if (flags & MAP_FIXED_NOREPLACE) {
            kspin_lock(&mm->lock);
            int clash = 0;
            for (struct vma *v = mm->vmas; v; v = v->next)
                if (v->start < addr + len && v->end > addr) { clash = 1; break; }
            kspin_unlock(&mm->lock);
            if (clash) return -EEXIST;
        }
    } else {
        addr = mm_reserve(mm, len, free_hint(mm, len, addr & ~0xFFFull));   /* atomic with other threads' mmap */
        if (!addr) return -ENOMEM;
        *resv = addr;
    }
    uint32_t vf = (anon && (flags & MAP_SHARED)) ? VM_SHARED | VM_ANONSHARE : 0;
    if (anon) {
        int r = mm_map(mm, addr, len, prot, vf);
        return r ? r : (long)addr;
    }
    /* an object with pages of its own (memfd, /dev/shm) */
    void *mo = 0;
    const struct kobj_ops *mops = proc_fd_ops(fd, &mo);
    if (mops && mops->mapfile) {
        int shared = (flags & 3) == MAP_SHARED || (flags & 3) == 3;
        int acc = proc_fd_getflags(fd) & 3;
        if (acc == O_WRONLY) return -EACCES;
        if (shared && (prot & PROT_WRITE) && acc != O_RDWR) return -EACCES;
        int err = -ENODEV;
        struct vfile *vfl = mops->mapfile(mo, shared && (prot & PROT_WRITE), &err);
        if (!vfl) return err;
        int r = mm_map_file(mm, addr, len, prot, shared ? VM_SHARED : 0, vfl, off >> 12);
        return r ? r : (long)addr;
    }
    if (mops) return -ENODEV;
    /* a file: a private copy of its bytes (MAP_SHARED writes do not go back), unless a case below maps it */
    vfs_file *vf2 = p_file(fd);
    if (!vf2) return -EBADF;
    uint64_t ppa;
    if (pcm_mmap(vf2, off, len, &ppa)) {
        int r = mm_map(mm, addr, len, prot, VM_SHARED);
        if (!r && (r = mm_insert_pages(mm, addr, &ppa, 1, prot, 0))) mm_unmap(mm, addr, len);
        return r ? r : (long)addr;
    }
    struct vfs_mmap dm = { off, len, prot, 0, 0, 0 };   /* a device that maps its own pages (DRM buffers) */
    if (vfs_ioctl(vf2, VFS_IOC_MMAP, &dm) == 0) {
        int r = dm.err ? dm.err : !dm.pages ? -ENODEV : mm_map(mm, addr, len, prot, VM_SHARED);
        if (!r) r = mm_insert_pages(mm, addr, dm.pages, len >> 12, prot, dm.wc);
        if (r && !dm.err && dm.pages) mm_unmap(mm, addr, len);
        kmfree(dm.pages);
        return r ? r : (long)addr;
    }
    /* pages on demand from the shared cache (not a writable shared mapping: those would
     * need writing back; not a file this program may write: the cache would go stale under it) */
    if (!((flags & 3) == MAP_SHARED && (prot & PROT_WRITE)) && (proc_fd_getflags(fd) & 3) == O_RDONLY) {
        /* wine-files: a file that has shared pages already (someone maps it MAP_SHARED, writable) is mapped from those, as
         * a private mapping (vm.c copies a page on its first write): it sees their stores and what write(2) puts into the
         * file, as on Linux, where the read-only cache saw neither */
        struct smap *se = sm_for_fd(fd, vf2);          /* no vfs_fstat for a file without them (ld.so's libraries) */
        if (se) {
            struct vfile *sv = sm_open(fd, vf2);        /* se's reference kept till then: the poller may not free them */
            sm_put(&se->vf);
            if (sv) {
                int r = FENCED(t) ? fence_maps(t, fd, vf2, sv) : 0;
                if (!r) r = mm_map_file(mm, addr, len, prot, 0, sv, off >> 12);
                sm_put(sv);
                return r ? r : (long)addr;
            }
        }
        struct vfile *fv = fc_open(fd, vf2);
        if (!fv && !FENCED(t)) fv = big_open(fd, vf2);
        if (fv) {
            int r = FENCED(t) ? fence_maps(t, fd, vf2, fv) : 0;
            if (!r) r = mm_map_file(mm, addr, len, prot, 0, fv, off >> 12);   /* takes its own reference */
            fc_put(fv);
            return r ? r : (long)addr;
        }
    }
    /* written back (sm_flush). A private mapping of a file opened for writing maps the same
     * pages, and vm.c copies a page on its first write (mm_protect keeps it so), as Linux does: until the program writes a
     * page it sees what MAP_SHARED mappings of the file store, before and after.  A copy taken here saw none of it: Wine's
     * read-only views of wineserver's session memory (window classes, desktops) are such mappings, and win32u stopped at
     * "Session object id doesn't match expected id" (no desktop window, wineboot hung) */
    int smap_shared = (flags & 3) == MAP_SHARED || (flags & 3) == 3;
    {
        int acc = proc_fd_getflags(fd) & 3;
        if (smap_shared && (acc == O_WRONLY || ((prot & PROT_WRITE) && acc != O_RDWR))) return -EACCES;
        /* review of wine-mmap: a private mapping takes the shared pages only when the file has them already (wineserver maps
         * its session memory MAP_SHARED before any client maps a view); else the copy below, as before.  sm_open reads the
         * whole file and sm_poll checksums it each second on CPU 0: a private mapping of any writable file paid that */
        struct smap *se = !smap_shared && acc == O_RDWR && sm_list ? sm_find(vf2) : 0;
        struct vfile *sv = acc == O_RDWR && (smap_shared || se) ? sm_open(fd, vf2) : 0;
        if (se) sm_put(&se->vf);                    /* after sm_open: meanwhile the poller may not free them */
        if (sv) {
            int r = FENCED(t) ? fence_maps(t, fd, vf2, sv) : 0;
            if (!r) r = mm_map_file(mm, addr, len, prot, smap_shared ? VM_SHARED : 0, sv, off >> 12);
            sm_put(sv);
            return r ? r : (long)addr;
        }
    }
    char *who = FENCED(t) && p_file(fd) == vf2 ? fence_who(fd) : 0;
    if (len > FC_MAX_PAGES * PAGE_SIZE) klog(KLOG_WARN, "linux: pid %d (%s) gets %llu MiB of a file as a copy in memory", proc_pid(t->p), proc_name(t->p), (unsigned long long)(len >> 20));
    int r = mm_map(mm, addr, len, prot | PROT_WRITE | PROT_READ, 0);
    uint8_t *buf = r ? 0 : kmalloc(65536);
    if (!buf) { kmfree(who); if (!r) mm_unmap(mm, addr, len); return r ? r : -ENOMEM; }
    for (uint64_t done = 0; done < len; ) {
        size_t c = len - done > 65536 ? 65536 : (size_t)(len - done);
        ssize_t n = vfs_pread(vf2, buf, c, off + done);
        if (n >= 0 && FENCED(t) && !fence_still(UFENCE(t->up), vf2, who)) n = -ESTALE;
        if (n < 0) { r = (int)n; break; }
        if (n == 0) break;
        if (ucopy_out(mm, addr + done, buf, (size_t)n, 1)) { r = -EFAULT; break; }
        done += (uint64_t)n;
        if ((size_t)n < c) break;
    }
    kmfree(buf);
    kmfree(who);
    if (!r && !(prot & PROT_WRITE)) r = mm_protect(mm, addr, len, prot);
    if (r) { mm_unmap(mm, addr, len); return r; }
    return (long)addr;
}

static long sys_mmap(struct uthread *t, int ap)
{
    uint64_t resv = 0;
    long r = sys_mmap_body(t, ap, &resv);
    if (resv && r < 0 && r > -4096) mm_unmap(t->up->mm, resv, page_up(UARG1(t)));   /* give the placeholder back */
    return r;
}

/* mremap(old, olen, nlen, flags, new).  musl's realloc grows big blocks with it, and its
 * pthread_getattr_np finds the main thread's stack with it (it probes until the answer is not ENOMEM; with ENOSYS
 * the stack was one page).  In place when the addresses after it are free, else (MAYMOVE, FIXED) the page-table
 * entries move: no byte is copied, a swapped-out page stays swapped out. */
#define MREMAP_MAYMOVE 1
#define MREMAP_FIXED   2
static long sys_mremap(struct uthread *t)
{
    struct mm *mm = t->up->mm;
    uint64_t old = UARG0(t), olen = page_up(UARG1(t)), nlen = page_up(UARG2(t)), naddr = UARG4(t);
    int fl = (int)UARG3(t);
    if ((old & 0xFFF) || !nlen || nlen > USER_TOP || !olen || olen > USER_TOP || (fl & ~3)) return -EINVAL;
    if ((fl & MREMAP_FIXED) && (!(fl & MREMAP_MAYMOVE) || (naddr & 0xFFF) || naddr < USER_MIN || naddr > USER_TOP - nlen ||
                                (naddr < old + olen && naddr + nlen > old))) return -EINVAL;
    if (old >= USER_TOP || old + olen > USER_TOP) return -EFAULT;
    if (nlen < olen && !(fl & MREMAP_FIXED)) {
        int r = mm_unmap(mm, old + nlen, olen - nlen);
        return r ? r : (long)old;
    }
    kspin_lock(&mm->lock);
    struct vma *v = mm_vma(mm, old);
    if (!v || v->start > old || v->end < old + olen) { kspin_unlock(&mm->lock); return -EFAULT; }
    if (!(fl & MREMAP_FIXED) && (nlen == olen || (v->end == old + olen && old + nlen <= USER_TOP &&
                                                  (!v->next || v->next->start >= old + nlen)))) {
        if (nlen > olen) v->end = old + nlen;
        kspin_unlock(&mm->lock);
        return (long)old;
    }
    uint32_t prot = v->prot, vf = v->flags & ~(uint32_t)(VM_STACK | VM_HEAP | VM_FWRITE);
    struct vfile *f = v->file;
    uint64_t pgoff = v->pgoff + ((old - v->start) >> 12);
    if (f) f->ops->get(f);
    kspin_unlock(&mm->lock);
    long r = -ENOMEM;
    if (!(fl & MREMAP_MAYMOVE)) goto out;
    uint64_t to = (fl & MREMAP_FIXED) ? naddr : mm_reserve(mm, nlen, free_hint(mm, nlen, 0));
    if (!to) goto out;
    r = f ? mm_map_file(mm, to, nlen, prot, vf, f, pgoff) : mm_map(mm, to, nlen, prot, vf);
    if (r) { if (!(fl & MREMAP_FIXED)) mm_unmap(mm, to, nlen); goto out; }
    uint64_t n = olen < nlen ? olen : nlen;
    for (uint64_t o = 0; o < n && !r;) {            /* up to 2 MiB of entries under the lock at a time */
        int wait = 0;
        kspin_lock(&mm->lock);
        for (int k = 0; k < 512 && o < n; k++) {
            uint64_t *pte = pte_walk(mm, old + o, 0);
            if (!pte) { o = ((old + o) | 0x1FFFFF) + 1 - old; continue; }      /* no table: the next 2 MiB */
            uint64_t e = *pte;
            if (e && !(e & (PTE_P | PTE_SWAP))) { wait = 1; break; }           /* on its way to or from swap */
            if (e) {
                uint64_t *q = pte_walk(mm, to + o, 1);
                if (!q) { r = -ENOMEM; break; }
                *pte = 0;
                *q = e;
                struct frame *fr = (e & PTE_P) ? pm_frame(e & PTE_ADDR) : 0;
                if (fr && fr->mmid == mm->id && fr->va == old + o) fr->va = to + o;
            }
            o += PAGE_SIZE;
        }
        tlb_shootdown(mm);
        kspin_unlock(&mm->lock);
        if (wait) p_sleep_ms(1);
        else task_yield();
    }
    /* out of page tables half-way: what moved cannot be told from what did not, so the program ends (as Linux's OOM) */
    if (r) { klog(KLOG_ERR, "linux: pid %d: mremap ran out of memory", proc_pid(t->p)); if (f) f->ops->put(f); ux_fatal(t, SIGKILL); }
    mm_unmap(mm, old, olen);
    r = (long)to;
out:
    if (f) f->ops->put(f);
    return r;
}

/* -------------------------------------------------------------- time */
static long put_ts(struct uthread *t, uint64_t u, uint64_t ns, int ap)
{
    int64_t ts[2];
    ts[0] = (int64_t)(ns / 1000000000ull);
    ts[1] = (int64_t)(ns % 1000000000ull);
    int r = ucopy_out(t->up->mm, u, ts, 16, !ap);
    return r == -EAGAIN ? NEED : r ? -EFAULT : 0;
}

static uint64_t proc_cpu_ns(struct uthread *t)
{
    uint64_t us = 0;
    for (struct uthread *u = t->up->threads; u; u = u->next) us += u->user_us + u->sys_us;
    return us * 1000;
}

/* the names threads give themselves (PR_SET_NAME), for /proc/PID/task/TID/comm; a slot per tid mod 1024 */
static struct tname { int pid, tid; char nm[16]; } tnames[1024];
static const char *tname_of(struct uthread *u)
{
    struct tname *n = &tnames[(unsigned)u->tid & 1023];
    return n->tid == u->tid && n->pid == proc_pid(u->p) && n->nm[0] ? n->nm : proc_name(u->p);
}

static struct uthread *tid_find(int tid);
static long sys_clock_gettime(struct uthread *t, int ap)
{
    uint64_t ns;
    int id = (int)UARG0(t);
    if (id < 0) {                                       /* pthread_getcpuclockid, clock_getcpuclockid */
        int who = ~(id >> 3);
        if (!(id & 4) && who && who != proc_pid(t->p)) {   /* another process's (Firefox about its children) */
            if (ap) return NEED;
            struct uthread *u = tid_find(who);
            if (!u || proc_pid(u->p) != who) return -EINVAL;
            return UARG1(t) ? put_ts(t, UARG1(t), proc_cpu_ns(u), ap) : 0;
        }
        if (!(id & 4)) id = 2;
        else {
            if (ap) return NEED;                        /* the thread list is CPU 0's */
            struct uthread *u = t->up->threads;
            while (u && u->tid != who) u = u->next;
            if (!u) return -EINVAL;
            return UARG1(t) ? put_ts(t, UARG1(t), (u->user_us + u->sys_us) * 1000, ap) : 0;
        }
    }
    switch (id) {
    case 0: case 5: case 8: case 11: ns = ux_real_ns(); break;
    case 1: case 4: case 6: case 7: case 9: ns = clock_ns(); break;
    case 2: ns = proc_cpu_ns(t); break;
    case 3: ns = (t->user_us + t->sys_us) * 1000; break;
    default: return -EINVAL;
    }
    if (!UARG1(t)) return 0;
    return put_ts(t, UARG1(t), ns, ap);
}

/* CPU 0's sleep to end (clock_ns); rel: a relative one, whose time left goes to urem when a signal cuts it short */
static long sleep_until(struct uthread *t, uint64_t end, uint64_t urem, int rel)
{
    for (;;) {
        uint64_t now = clock_ns();
        if (now >= end) return 0;
        uint64_t ms = (end - now + 999999) / 1000000;
        if (ms > 1000) ms = 1000;
        int r = p_sleep_ms((uint32_t)ms);
        if (r == -EINTR || ux_should_stop() || (pending_mask(t) & ~t->sigmask)) {
            if (urem && rel) {
                now = clock_ns();
                put_ts(t, urem, end > now ? end - now : 0, 0);
            }
            if (ptr_n) ptr_sleep_end(t, rel ? end : 0, urem);     /* a stop's restart sleeps to the same end (ux_ptrace.c) */
            return -EINTR;
        }
    }
}
static long sys_nanosleep(struct uthread *t, uint64_t ureq, uint64_t urem, int absolute, int clk)
{
    struct mm *mm = t->up->mm;
    int64_t ts[2];
    if (ucopy_in(mm, ts, ureq, 16, 1)) return -EFAULT;
    if (ts[0] < 0 || ts[1] < 0 || ts[1] >= 1000000000) return -EINVAL;
    uint64_t ns = (uint64_t)ts[0] * 1000000000ull + (uint64_t)ts[1];
    if (absolute) {
        uint64_t now = (clk == 0 || clk == 5) ? ux_real_ns() : clock_ns();
        ns = ns > now ? ns - now : 0;
    }
    return sleep_until(t, clock_ns() + ns, urem, !absolute);
}

/* -------------------------------------------------------------- ids, limits */
static long sys_uname(struct uthread *t)
{
    /* version: the kernel's build id (ring-3 About reads it when /etc/devios-release is absent) */
    const char *const f[6] = { "Linux", "devios", "6.6.0-devios", debug_build_id(), "x86_64", "(none)" };
    uint8_t *b = kzalloc(390);
    char *h = 0;
    size_t hn = 0;
    if (!b) return -ENOMEM;
    for (int i = 0; i < 6; i++) strlcpy((char *)b + i * 65, f[i], 65);
    if (!vfs_read_all("/etc/hostname", (void **)&h, &hn, 256) && h) {       /* the computer's name (Settings) */
        size_t k = 0;
        while (k < hn && k < 64 && h[k] > ' ') k++;
        if (k) { memcpy(b + 65, h, k); b[65 + k] = 0; }
        kmfree(h);
    }
    int r = ucopy_out(t->up->mm, UARG0(t), b, 390, 1);
    kmfree(b);
    return r ? -EFAULT : 0;
}

static long sys_prlimit(struct uthread *t, int res, uint64_t newp, uint64_t oldp, int ap)
{
    (void)newp;
    uint64_t lim[2] = { ~0ull, ~0ull };
    if (res == 3) lim[0] = STACK_SIZE;
    else if (res == 7) { lim[0] = 1024; lim[1] = PROC_FD_LIMIT; }   /* jellyfin: Linux's soft 1024 (select's fd_set); the core allows the hard one */
    else if (res == 4) lim[0] = lim[1] = 0;
    else if (res < 0 || res > 15) return -EINVAL;
    if (oldp) {
        int r = ucopy_out(t->up->mm, oldp, lim, 16, !ap);
        if (r) return r == -EAGAIN ? NEED : -EFAULT;
    }
    return 0;
}

static long sys_getaffinity(struct uthread *t, int ap)
{
    uint64_t len = UARG1(t), m = 0;
    int n = smp_cpus();
    if (len < 8) return -EINVAL;
    for (int i = 0; i < n && i < 64; i++) m |= 1ull << i;
    int r = ucopy_out(t->up->mm, UARG2(t), &m, 8, !ap);
    if (r) return r == -EAGAIN ? NEED : -EFAULT;
    return 8;
}

static long sys_arch_prctl(struct uthread *t, int ap)
{
    uint64_t a = UARG1(t);
    switch ((int)UARG0(t)) {
    case 0x1002: if (a >= USER_TOP) return -EPERM; t->fsbase = a; return 0;
    case 0x1001: if (a >= USER_TOP) return -EPERM; t->gsbase = a; return 0;
    case 0x1003:
    case 0x1004: {
        uint64_t v = (int)UARG0(t) == 0x1003 ? t->fsbase : t->gsbase;
        int r = ucopy_out(t->up->mm, a, &v, 8, !ap);
        return r == -EAGAIN ? NEED : r ? -EFAULT : 0; }
    }
    return -EINVAL;
}

static long sys_sysinfo(struct uthread *t)
{
    uint8_t b[112];
    uint64_t tot, fr, used, st, sf;
    memset(b, 0, sizeof b);
    pm_stats(&tot, &fr, &used);
    swap_totals(&st, &sf);
    uint64_t lim = pm_limit_pages();
    put64(b, clock_ms() / 1000);                        /* uptime */
    put64(b + 32, (uint64_t)mem_total_mb() << 20);      /* totalram */
    put64(b + 40, lim > used ? (lim - used) * 4096 : 0);
    put64(b + 64, st * 4096);
    put64(b + 72, sf * 4096);
    uint16_t np = (uint16_t)proc_count();
    memcpy(b + 80, &np, 2);
    put32(b + 104, 1);                                  /* mem_unit */
    return ucopy_out(t->up->mm, UARG0(t), b, sizeof b, 1) ? -EFAULT : 0;
}

static long sys_getrandom(struct uthread *t)
{
    uint64_t u = UARG0(t), n = UARG1(t);
    uint8_t buf[256];
    if (n > (1u << 25)) n = 1u << 25;
    for (uint64_t done = 0; done < n; ) {
        size_t c = n - done > sizeof buf ? sizeof buf : (size_t)(n - done);
        rng_bytes(buf, c);
        if (ucopy_out(t->up->mm, u + done, buf, c, 1)) return done ? (long)done : -EFAULT;
        done += c;
    }
    return (long)n;
}

/* the syscalls an AP may do itself (ap = 1), or CPU 0 (ap = 0); NEED otherwise */
/* A program that waits by asking again and again (recv that does not wait, MSG_DONTWAIT): each question took the thread's
 * kernel task and the kernel's lock, 13 us, 45000 times in one answer of the language model, and whoever had to bring the
 * data stood in line behind it.  Now the CPU that runs the thread answers by itself while nothing has changed: every
 * change of what a socket has to give moves kpoll_gen (kpoll_kick), and what a program does to its open files moves
 * ask_files.  An entry belongs to one thread; only that thread's calls write it (another one with the same place in the
 * table takes it over: then the number does not fit, looked at before and after). */
static struct asked { volatile int tid; int fd, flags; uint32_t gen, files; struct uproc *up; } asked[512];
static uint32_t ask_files;
static uint64_t ask_again;                              /* answered that way (/proc/cpustat) */
static int ask_same(struct uthread *t, int fd, int flags)
{
    struct asked *a = &asked[(unsigned)t->tid & 511];
    if (a->tid != t->tid) return 0;
    int same = a->fd == fd && a->flags == flags && a->up == t->up && a->gen == kpoll_gen() &&
               a->files == __atomic_load_n(&ask_files, __ATOMIC_ACQUIRE);
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (!same || a->tid != t->tid) return 0;
    ask_again++;                                        /* not exact with several CPUs */
    return 1;
}
/* the kernel's lock is held: fd had nothing when kpoll_gen was gen */
static void ask_note(struct uthread *t, int fd, int flags, uint32_t gen)
{
    struct asked *a = &asked[(unsigned)t->tid & 511];
    __atomic_store_n(&a->tid, 0, __ATOMIC_SEQ_CST);
    a->fd = fd;
    a->flags = flags;
    a->gen = gen;
    a->files = ask_files;
    a->up = t->up;
    __atomic_store_n(&a->tid, t->tid, __ATOMIC_SEQ_CST);
}
/* calls that change what a number of an open file stands for, or whether it waits */
static void ask_changed(struct uthread *t, long nr, int a1)
{
    int wait = (nr == 72 && a1 == 4) || (nr == 16 && a1 == 0x5421);     /* F_SETFL, FIONBIO: also for the other programs that have the file */
    if (!wait && nr != 3 && nr != 33 && nr != 59 && nr != 60 && nr != 231 && nr != 292 && nr != 436) return;
    __atomic_add_fetch(&ask_files, 1, __ATOMIC_SEQ_CST);
    ln_drop_up(wait ? 0 : t->up);
}

static long sys_fast(struct uthread *t, long nr, int ap)
{
    struct mm *mm = t->up->mm;
    switch (nr) {
    case 12: return sys_brk(t);
    case 9: return sys_mmap(t, ap);
    case 11: return mm_unmap(mm, UARG0(t), UARG1(t));
    case 10: return mm_protect(mm, UARG0(t), UARG1(t), (uint32_t)UARG2(t) & 7);
    case 28: return (int)UARG2(t) == 4 ? mm_discard(mm, UARG0(t), UARG1(t)) :       /* madvise: DONTNEED, WILLNEED */
                    (int)UARG2(t) == 3 ? big_advise(t, UARG0(t), UARG1(t), ap) : 0;
    case 25: return ap ? NEED : sys_mremap(t);
    case 202: return sys_futex(t, ap);
    case 449: return sys_futex_waitv(t, ap);           /* wine-sync */
    case 228: return sys_clock_gettime(t, ap);
    case 35: return ap ? sleep_park(t, UARG0(t), UARG1(t), 0, 1) : NEED;
    case 230: return ap ? sleep_park(t, UARG2(t), UARG3(t), (UARG1(t) & 1) != 0, (int)UARG0(t)) : NEED;
    case 229: return UARG1(t) ? put_ts(t, UARG1(t), 1, ap) : 0;
    case 96: {
        if (!UARG0(t)) return 0;
        uint64_t ns = ux_real_ns();
        int64_t tv[2] = { (int64_t)(ns / 1000000000ull), (int64_t)(ns % 1000000000ull / 1000) };
        int r = ucopy_out(mm, UARG0(t), tv, 16, !ap);
        return r == -EAGAIN ? NEED : r ? -EFAULT : 0; }
    case 201: {
        int64_t s = (int64_t)(ux_real_ns() / 1000000000ull);
        if (UARG0(t)) {
            int r = ucopy_out(mm, UARG0(t), &s, 8, !ap);
            if (r) return r == -EAGAIN ? NEED : -EFAULT;
        }
        return s; }
    case 0: case 1: case 7: case 44: case 46: case 47: return ap ? ln_fast(t, nr) : NEED;  /* read, write, poll, sendto, sendmsg, recvmsg (smp-net) */
    case 232: case 281: case 271: return ap ? ln_fast(t, nr) : NEED;                     /* smp-linux: epoll_wait, epoll_pwait, ppoll */
    case 45: {                                                                            /* recvfrom */
        long r = ap ? ln_fast(t, nr) : NEED;
        return r == NEED && ap && ask_same(t, (int)UARG0(t), (int)UARG3(t)) ? -EAGAIN : r; }
    case 39: return proc_pid(t->p);
    case 110: return proc_ppid(t->p);
    case 186: return t->tid;
    case 102: case 104: case 107: case 108: return 0;   /* uid, gid, euid, egid: root */
    case 158: return sys_arch_prctl(t, ap);
    case 218: t->clear_tid = UARG0(t); return t->tid;
    case 273: return 0;                                 /* set_robust_list */
    case 334: return -ENOSYS;                           /* rseq */
    case 14: return sys_sigprocmask(t, ap);
    case 24: return 0;                                  /* sched_yield */
    case 204: return sys_getaffinity(t, ap);
    case 203: return 0;
    case 302: return sys_prlimit(t, (int)UARG1(t), UARG2(t), UARG3(t), ap);
    case 97: return sys_prlimit(t, (int)UARG0(t), 0, UARG1(t), ap);
    case 160: return 0;                                 /* setrlimit */
    /* what glibc, GLib and Firefox ask for */
    case 26: return ap ? NEED : sm_msync(mm, UARG0(t), UARG1(t));   /* msync */
    case 221: return ap ? NEED : sys_fadvise((int)UARG0(t), (int64_t)UARG1(t), (int64_t)UARG2(t), (int)UARG3(t));   /* fadvise64 */
    case 187: return ap ? NEED : sys_fadvise((int)UARG0(t), (int64_t)UARG1(t), (int64_t)UARG2(t), 3);              /* readahead */
    case 285: return ap ? NEED : ux_fallocate((int)UARG0(t), (int)UARG1(t), UARG2(t), UARG3(t));   /* memfds and files of the disk (linux_fs.c) */
    case 188: case 189: case 190: case 191: case 192: case 193:
    case 194: case 195: case 196: case 197: case 198: case 199: return -EOPNOTSUPP;   /* *xattr */
    case 237: case 238: return 0;                       /* mbind, set_mempolicy: one memory node */
    case 239: {                                         /* get_mempolicy: MPOL_DEFAULT, node 0 only */
        int zero = 0;
        if (UARG0(t)) {
            int r = ucopy_out(mm, UARG0(t), &zero, 4, !ap);
            if (r) return r == -EAGAIN ? NEED : -EFAULT;
        }
        uint64_t bits = UARG2(t), one = 1;
        if (UARG1(t) && bits) {
            int r = ucopy_out(mm, UARG1(t), &one, 8, !ap);   /* the node mask: node 0 */
            if (r) return r == -EAGAIN ? NEED : -EFAULT;
        }
        return 0; }
    case 140: return 20;                                /* getpriority: nice 0 */
    case 141: return 0;                                 /* setpriority */
    case 142: return 0;                                 /* sched_setparam */
    case 145: return 0;                                 /* sched_getscheduler: SCHED_OTHER */
    case 144: {                                         /* sched_setscheduler: normal policies only */
        uint64_t pol = UARG1(t) & ~0x40000000ull;
        return pol == 1 || pol == 2 || pol == 6 ? -EPERM : 0; }
    case 146: return UARG0(t) == 1 || UARG0(t) == 2 ? 99 : 0;   /* sched_get_priority_max */
    case 147: return UARG0(t) == 1 || UARG0(t) == 2 ? 1 : 0;    /* sched_get_priority_min */
    case LPTEST_SYSCALL: return lptest_syscall((long)UARG0(t));   /* the live-patch probe */
    }
    return NEED;
}

/* a guest that waits in HLT parks its thread like a futex wait: KVM_RUN runs again (rip stands at it) when
 * ux_unpark_halt, the deadline (clock_ns, 0 = none) or a signal takes it off the list.  1: parked; 0: ready() says there
 * is something to do already; -1: a signal waits */
int ux_park_halt(struct uthread *t, uint64_t deadline, int (*ready)(void *), void *arg);
int ux_park_halt(struct uthread *t, uint64_t deadline, int (*ready)(void *), void *arg)
{
    fpu_save_here(t);
    kspin_lock(&fw_lock);
    int pend = pk_hold(t);                      /* bots-lost */
    t->pk_mm = 0;
    t->pk_uaddr = 0;
    t->pk_bits = 0;
    t->pk_deadline_ns = deadline;
    t->pk_sleep = 2;
    t->pk_rem_uaddr = 0;
    t->parked = 1;
    t->pk_next = pk_head;
    pk_head = t;
    if (deadline && deadline < pk_soonest) { pk_soonest = deadline; tm_need(deadline); }
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    int stop = t->kick || pk_should_stop(t), go = !stop && ready(arg);
    if (stop || go) {
        pk_unlink_locked(t);
        t->pk_sleep = 0;
        t->pending = pend;
    }
    kspin_unlock(&fw_lock);
    return stop ? -1 : !go;
}
void ux_unpark_halt(struct uthread *t);
void ux_unpark_halt(struct uthread *t)
{
    kspin_lock(&fw_lock);
    struct uthread *q = pk_head;             /* the caller does not know whether the thread still lives: the list does */
    while (q && q != t) q = q->pk_next;
    int was = q && q->pk_sleep == 2;
    if (was) {
        pk_unlink_locked(t);
        t->pk_sleep = 0;
    }
    kspin_unlock(&fw_lock);
    if (was) sched_enqueue(t);
}

/* kvm.ko (kernel/addons/kvm) runs a guest right in the KVM_RUN of a thread on an AP: it says so when it comes and
 * goes (mod_symbol, so neither add-on needs the other to be loaded; a new linux.ko keeps the variable) */
static int (*volatile ux_kvm_fn)(struct percpu *pc, struct uthread *t);
void ux_set_kvm(int (*fn)(struct percpu *pc, struct uthread *t));
void ux_set_kvm(int (*fn)(struct percpu *pc, struct uthread *t)) { ux_kvm_fn = fn; }

static int ux_fast_call(struct percpu *pc, struct uthread *t);
int ux_fast_syscall(struct percpu *pc, struct uthread *t)
{
    pk_late_check(pc->idx);                     /* timed waits CPU 0 is late with */
    long nr = (long)t->regs.rax;
    int r = ux_fast_call(pc, t);
    if (r == 0 && nr >= 0 && (long)t->regs.rax == nr) t->restart_nr = nr;  /* bots-lost: CPU 0 does it; the mark (see pk_hold) */
    return r;
}
static int ux_fast_call(struct percpu *pc, struct uthread *t)
{
    if (FENCED(t) ? !fence_fast(t) : CAGED(t)) return 0;    /* before KVM's way, which would go round the cage */
    if (ptr_n && ptr_traced(t)) return 0;                   /* traced: every call on CPU 0, past the tracer's stops (ux_ptrace.c) */
    if (t->regs.rax == 16 && ((uint32_t)t->regs.rsi >> 8 & 0xFF) == 0xAE) {      /* ioctl, KVM's letter */
        int (*k)(struct percpu *, struct uthread *) = ux_kvm_fn;
        ln_kvm = 1;                                          /* its eventfds may stand for a guest's interrupts */
        return k ? k(pc, t) : 0;
    }
    int tr = trc_mine(t);
    long nr = (long)t->regs.rax;
    uint64_t in = tr ? clock_ns() : 0, a0 = UARG0(t), a1 = UARG1(t), a2 = UARG2(t);
    /* poll, ppoll, epoll_wait and epoll_pwait park in a lane too; without their own line the wait showed as
     * the thread's own time ("back"), and a glib main loop that waited 80 ms looked busy */
    struct trc *e = tr && (nr == 202 || nr == 35 || nr == 230 || nr == 449 || nr == 7 || nr == 271 || nr == 232 || nr == 281)
                    ? trc_park(t, nr, in, a0, a1, a2) : 0;   /* t may run elsewhere already once it is parked */
    long r = sys_fast(t, nr, 1);
    if (e) { e->ret = r; if (r != UX_PARKED) e->out = e->last = clock_ns(); }
    if (tr && (r == NEED || !e) && r != UX_PARKED) trc_fast(t, nr, in, a0, a1, a2, r);
    if (r == NEED) return 0;
    if (r == UX_PARKED) return 2;
    t->regs.rax = (uint64_t)r;
    return 1;
}

/* -------------------------------------------------------------- processes */
/* ux_thread_task (a new thread's K task) is the core's (uxcore.c) */

/* Memory that a fork shares (MAP_SHARED | MAP_ANONYMOUS): mm_fork hands on the pages that are there, and one that was not touched yet would become one for each
 * side.  So they are made here, before it: at most FORK_SHARE new pages, and a line in the log when there are more.  Only areas that sys_mmap marked: a
 * device's area (sound, the graphics cards) is shared and without a file too, and its holes are the driver's */
#define FORK_SHARE 4096
static void fork_share(struct mm *mm)
{
    uint64_t at = 0, left = FORK_SHARE;
    for (;;) {
        uint64_t a = 0, e = 0;
        int w = 0;
        kspin_lock(&mm->lock);
        for (struct vma *v = mm->vmas; v && !e; v = v->next) {
            if (v->file || !(v->flags & VM_ANONSHARE) || !(v->prot & (PROT_READ | PROT_WRITE)) || v->end <= at) continue;
            a = v->start > at ? v->start : at;
            e = v->end;
            w = (v->prot & PROT_WRITE) != 0;
        }
        kspin_unlock(&mm->lock);
        if (!e) return;
        for (; a < e && left; a += PAGE_SIZE) {
            uint64_t had = mm->rss;
            if (!vm_user_pa(mm, a, w)) break;           /* no memory: mm_fork will say so */
            if (mm->rss != had) left--;
        }
        if (!left) { klog(KLOG_WARN, "linux: a fork with more than %d MB of shared memory not used yet: the rest of it is not shared", FORK_SHARE / 256); return; }
        at = e;
    }
}

static void (*volatile ux_kvm_fork)(struct mm *mm, int after);
void ux_set_kvm_fork(void (*fn)(struct mm *mm, int after));
void ux_set_kvm_fork(void (*fn)(struct mm *mm, int after)) { ux_kvm_fork = fn; }

static long ux_clone(struct uthread *t, uint64_t flags, uint64_t newsp, uint64_t ptid, uint64_t ctid, uint64_t tls)
{
    struct uproc *up = t->up;
    struct proc *p = t->p;
    if (flags & 0x7E020000ull) return -EINVAL;          /* no namespaces (CLONE_NEW*) */
    if ((flags & CLONE_SETTLS) && tls >= USER_TOP) return -EPERM;     /* as arch_prctl; the core would load it into the CPU as it is */
    if (FENCED(t)) {
        long r = fence_clone(t, flags);
        if (r) return r;
    }
    if (flags & CLONE_THREAD) {
        if (!(flags & CLONE_VM) || !(flags & CLONE_SIGHAND)) return -EINVAL;
        struct uthread *n = ut_new(up, p);
        if (!n) return -EAGAIN;
        n->regs = t->regs;
        n->regs.rax = 0;
        if (newsp) n->regs.rsp = newsp;
        n->fsbase = (flags & CLONE_SETTLS) ? tls : t->fsbase;
        n->gsbase = t->gsbase;
        fpu_copy(n, t);
        n->sigmask = t->sigmask;
        n->tid = proc_alloc_pid();
        if (flags & CLONE_CHILD_CLEARTID) n->clear_tid = ctid;
        uint32_t id = (uint32_t)n->tid;
        if (flags & CLONE_PARENT_SETTID) ucopy_out(up->mm, ptid, &id, 4, 1);
        if (flags & CLONE_CHILD_SETTID) ucopy_out(up->mm, ctid, &id, 4, 1);
        int ev = ptr_n ? ptr_clone_child(t, n, proc_pid(p), flags) : 0;    /* traced: the new thread too (ux_ptrace.c) */
        int k = task_spawn(proc_name(p), ux_thread_task, n, 48 * 1024);
        if (k < 0) { if (ev) ptr_forget(n->tid); ut_unlink(n); ut_free(n); return -EAGAIN; }
        n->ktid = k;
        task_set_user(k, p);
        task_set_movable(k, 1);                 /* its system calls may run on the AP it is on */
        if (sched_ap_count() > 0) sched_enqueue(n);
        if (ev) ptr_event(t, ev, (uint64_t)n->tid);
        return n->tid;
    }
    struct proc *c = proc_fork_new(p);
    if (!c) return -EAGAIN;
    struct uproc *cu = up_new(c);
    struct uthread *n = cu ? ut_new(cu, c) : 0;
    if (n) {
        if (flags & CLONE_VM) {
            cu->mm = up->mm;
            kspin_lock(&up->mm->lock);
            up->mm->users++;
            kspin_unlock(&up->mm->lock);
        } else {
            void (*k)(struct mm *, int) = ux_kvm_fork;             /* a program with a virtual machine: kvm_main.c, kvm_forked */
            if (k) k(up->mm, 0);
            fork_share(up->mm);
            cu->mm = mm_fork(up->mm);
            if (k) k(up->mm, 1);
            if (cu->mm) ptr_auxv_fork(up->mm, cu->mm);  /* /proc/PID/auxv (ux_ptrace.c) */
        }
    }
    if (!n || !cu->mm) {
        if (n) { ut_unlink(n); ut_free(n); }
        if (cu) up_free(cu);
        proc_discard(c);
        return -ENOMEM;
    }
    memcpy(cu->sa, up->sa, sizeof up->sa);
    if (pers_get(up)) pers_set(cu, pers_get(up));       /* wine-sync: fork hands the personality on */
    if (FENCED(t)) fence_born(cu);
    else cage_born(cu);
    exe_set(cu, exe_of(up));
    cu->main = n;
    n->regs = t->regs;
    n->regs.rax = 0;
    if (newsp) n->regs.rsp = newsp;
    n->fsbase = (flags & CLONE_SETTLS) ? tls : t->fsbase;
    n->gsbase = t->gsbase;
    fpu_copy(n, t);
    n->sigmask = t->sigmask;
    n->ss_sp = t->ss_sp;
    n->ss_size = t->ss_size;
    n->ss_flags = t->ss_flags;
    n->tid = proc_pid(c);
    if (flags & CLONE_CHILD_CLEARTID) n->clear_tid = ctid;
    uint32_t id = (uint32_t)n->tid;
    if (flags & CLONE_PARENT_SETTID) ucopy_out(up->mm, ptid, &id, 4, 1);
    if (flags & CLONE_CHILD_SETTID) ucopy_out(cu->mm, ctid, &id, 4, 1);
    proc_set_ux(c, cu);
    if (flags & CLONE_VFORK) {
        cu->vfork_parent = t;
        t->vfork_child = cu;
        t->vfork_done = 0;
    }
    int ev = ptr_n ? ptr_clone_child(t, n, proc_pid(c), flags) : 0;    /* traced: the child too (ux_ptrace.c) */
    int k = proc_start_task(c, 160 * 1024);
    if (k < 0) {
        /* proc_start_task freed the process; the memory is ours */
        if (ev) ptr_forget(n->tid);
        t->vfork_child = 0;
        mm_put(cu->mm);
        ut_unlink(n);
        ut_free(n);
        up_free(cu);
        return -EAGAIN;
    }
    n->ktid = k;
    int pid = n->tid;
    if (FENCED(t)) fence_started(up, pid);
    if (ev) ptr_event(t, ev, (uint64_t)pid);           /* PTRACE_EVENT_FORK/VFORK/CLONE, before a vfork's wait */
    if (flags & CLONE_VFORK) {
        uint64_t woken[2] = { 0, 0 };
        t->blocked_on = &t->vfork_q;
        while (!t->vfork_done && t->vfork_child && !up->exiting && !t->dead &&
               !(*proc_sigpend_ptr(p) & (1u << SIGKILL))) {
            waitq_wait(&t->vfork_q);
            if (FENCED(t) && !t->vfork_done) fence_vfork(pid, woken);
        }
        t->blocked_on = 0;
        if (t->vfork_child) { t->vfork_child->vfork_parent = 0; t->vfork_child = 0; }
        if (ev) ptr_vfork_done(t, pid);                 /* PTRACE_EVENT_VFORK_DONE (ux_ptrace.c) */
    }
    if (!strncmp(proc_name(p), "firefox", 7) && !FENCED(t))     /* Firefox's process tree in the log */
        klog(KLOG_INFO, "linux: pid %d %s: fork pid %ld (flags %llx)", proc_pid(p), proc_name(p), (long)pid,
             (unsigned long long)flags);
    return pid;
}

/* ux_fork_main is the core's (uxcore.c) */

/* a NULL-terminated string array from the program, kmalloc'd */
static void strv_free(char **v)
{
    if (!v) return;
    for (char **s = v; *s; s++) kmfree(*s);
    kmfree(v);
}

static char **ustrv_in(struct mm *mm, uint64_t u, char *tmp, size_t tcap, size_t *total, int *err)
{
    int n = 0, cap = 16;
    char **v = kzalloc(sizeof(char *) * (size_t)cap);
    *err = -ENOMEM;
    if (!v) return 0;
    for (; u; n++) {
        uint64_t ptr;
        if (ucopy_in(mm, &ptr, u + 8 * (uint64_t)n, 8, 1)) { *err = -EFAULT; goto fail; }
        if (!ptr) break;
        if (n + 2 > cap) {
            if (cap >= 65536) { *err = -E2BIG; goto fail; }
            char **nv = krealloc(v, sizeof(char *) * (size_t)cap * 2);
            if (!nv) goto fail;
            v = nv;
            cap *= 2;
        }
        int l = ustr_in(mm, tmp, ptr, tcap, 1);
        if (l < 0) { *err = l == -ENAMETOOLONG ? -E2BIG : -EFAULT; goto fail; }
        *total += (size_t)l + 1;
        if (*total > (2u << 20)) { *err = -E2BIG; goto fail; }
        v[n] = kstrdup(tmp);
        if (!v[n]) goto fail;
        v[n + 1] = 0;
    }
    v[n] = 0;
    return v;
fail:
    v[n] = 0;
    strv_free(v);
    return 0;
}

/* replace the image of t's process with an ELF; 0 or -errno (the old image intact) */
static int ux_load_elf(struct uthread *t, const char *full, char **av, char **envp, const char *fn)
{
    struct uproc *up = t->up;
    struct mm *nm = mm_new();
    if (!nm) return -ENOMEM;
    struct elf_image img;
    uint64_t sp;
    exp_calls++;
    int r = elf_load(nm, full, &img);
    uint64_t t0 = task_cpu_self_us();
    if (!r) r = elf_stack(nm, &img, av, envp, fn, &sp);
    exp_add(EXP_STACK, &t0);
    if (r) { mm_put(nm); exp_add(EXP_DROP, &t0); return r; }
    /* the point of no return */
    struct uthread *vp = up->vfork_parent;
    if (vp) {
        vp->vfork_done = 1;
        vp->vfork_child = 0;
        waitq_wake_all(&vp->vfork_q);
        up->vfork_parent = 0;
    }
    struct mm *old = up->mm;
    up->mm = nm;
    if (old) mm_put(old);
    for (int s = 1; s <= 64; s++)
        if (up->sa[s].handler > 1) memset(&up->sa[s], 0, sizeof up->sa[s]);
    up->sa[0].mask = up->sa[0].restorer = 0;            /* the fence stays, these two were the old program's */
    memset(&t->regs, 0, sizeof t->regs);
    t->regs.rip = img.entry;
    t->regs.rsp = sp;
    t->regs.rflags = 0x202;
    t->fsbase = t->gsbase = 0;
    fpu_init_thread(t);
    t->ss_sp = t->ss_size = 0;
    t->ss_flags = SS_DISABLE;
    t->clear_tid = 0;
    t->restart_nr = -1;
    exp_add(EXP_DROP, &t0);
    return 0;
}

static long ux_execve(struct uthread *t, uint64_t upath, uint64_t uargv, uint64_t uenvp)
{
    struct uproc *up = t->up;
    struct proc *p = t->p;
    struct mm *mm = up->mm;
    long r;
    char *buf = kmalloc(4 * VFS_PATH_MAX + 128 * 1024);
    if (!buf) return -ENOMEM;
    char *path = buf, *full = buf + VFS_PATH_MAX, *interp = buf + 2 * VFS_PATH_MAX;
    char *iarg = interp + 256, *ifull = buf + 3 * VFS_PATH_MAX, *tmp = buf + 4 * VFS_PATH_MAX;
    char **argv = 0, **envp = 0, **av = 0;
    struct { char in[256], arg[256]; } *lv = 0;           /* nested interpreters (below) */
    uint64_t t0 = task_cpu_self_us();                   /* p1-exec-vfs: /proc/cpustat's execve line */
    int e = ustr_in(mm, path, upath, VFS_PATH_MAX, 1);
    if (e < 0) { r = e; goto out; }
    if (!e) { r = -ENOENT; goto out; }
    if (!strcmp(path, "/proc/self/exe")) {              /* re-exec oneself (Firefox, Chromium) */
        proc_fd_path(-1, tmp, VFS_PATH_MAX);
        if (!tmp[0]) { r = -ENOENT; goto out; }
        strlcpy(path, tmp, VFS_PATH_MAX);
    }
    if (FENCED(t) && (r = fence_exec(t, path, VFS_PATH_MAX))) goto out;
    size_t total = 0;
    argv = ustrv_in(mm, uargv, tmp, 128 * 1024, &total, &e);
    if (!argv) { r = e; goto out; }
    envp = ustrv_in(mm, uenvp, tmp, 128 * 1024, &total, &e);
    if (!envp) { r = e; goto out; }
    exp_add(EXP_ARGS, &t0);
    int kind = proc_exec_kind(path, full, VFS_PATH_MAX, interp, 256, iarg, 256);
    if (kind < 0) { r = kind; goto out; }
    av = argv;
    if (kind == 1) {
        /* A script's interpreter may itself be a script, as on Linux (up to 4 levels, then -ELOOP): "#!/usr/bin/env node"
         * with DeviOS's /usr/bin/env, a dvsh script, was refused before (npm, many Python scripts).  lv[0] is
         * the script's interpreter, lv[1] that interpreter's own, ...; argv becomes "lv[n-1] ... lv[0] script args" */
        if (!(lv = kmalloc(sizeof *lv * 5))) { r = -ENOMEM; goto out; }
        strlcpy(lv[0].in, interp, sizeof lv[0].in);
        strlcpy(lv[0].arg, iarg, sizeof lv[0].arg);
        int n = 1, k2;
        for (;;) {
            if (FENCED(t) && (r = fence_exec(t, lv[n - 1].in, sizeof lv[n - 1].in))) goto out;
            k2 = proc_exec_kind(lv[n - 1].in, ifull, VFS_PATH_MAX, lv[n].in, sizeof lv[n].in, lv[n].arg, sizeof lv[n].arg);
            if (k2 < 0) { r = k2; goto out; }
            if (k2 != 1) break;
            if (++n > 4) { r = -ELOOP; goto out; }
        }
        int argc = 0;
        while (argv[argc]) argc++;
        av = kmalloc(sizeof(char *) * (size_t)(argc + 2 * n + 2));
        if (!av) { r = -ENOMEM; goto out; }
        int k = 0;
        for (int i = n - 1; i >= 0; i--) {
            av[k++] = lv[i].in;
            if (lv[i].arg[0]) av[k++] = lv[i].arg;
        }
        av[k++] = path;         /* the name given to execve, as Linux; not full, which becomes
                                 * the interpreter's path below (the script ran its own interpreter) */
        for (int i = 1; i < argc; i++) av[k++] = argv[i];
        av[k] = 0;
        kind = k2;
        strlcpy(tmp, full, VFS_PATH_MAX);               /* the script, for AT_EXECFN */
        strlcpy(full, ifull, VFS_PATH_MAX);
    } else {
        strlcpy(tmp, path, VFS_PATH_MAX);
    }
    if (FENCED(t) && (r = fence_exec_elf(t, kind, full))) goto out;
    if (t != up->main || up->nthreads > 1) { r = -ENOSYS; goto out; }   /* exec from a threaded program: not yet */
    exp_add(EXP_KIND, &t0);
    r = ux_load_elf(t, full, av, envp, tmp);            /* kind 3: every program is an ELF one */
    t0 = task_cpu_self_us();
    if (!r) { plk_exec(t); proc_exec_reset(p, full, av, envp); exe_set(up, full); }     /* before the close-on-exec ones go */
    exp_add(EXP_RESET, &t0);
    if (strstr(full, "firefox") && !FENCED(t)) {        /* which Firefox process this is */
        int n = 0;
        while (av[n]) n++;
        klog(KLOG_INFO, "linux: pid %d exec %s (%d args%s%s%s%s): %d", proc_pid(p), full, n, n > 1 ? ", " : "",
             n > 1 ? av[1] : "", n > 2 ? " ... " : "", n > 2 ? av[n - 1] : "", (int)r);
    }
out:
    if (av && av != argv) kmfree(av);
    if (lv) kmfree(lv);
    strv_free(argv);
    strv_free(envp);
    kmfree(buf);
    return r;
}

/* the first image of a process spawned with an ELF file (proc_spawn) */
int ux_exec_main(struct proc *p, const char *path, char **argv, char **envp)
{
    struct uproc *up = up_new(p);
    struct uthread *t = up ? ut_new(up, p) : 0;
    if (!t) {
        if (up) up_free(up);
        p_dprintf(2, "%s: out of memory\n", argv && argv[0] ? argv[0] : path);
        return 126;
    }
    up->main = t;
    t->tid = proc_pid(p);
    t->ktid = task_self();
    proc_set_ux(p, up);
    int r = ux_load_elf(t, path, argv, envp, argv && argv[0] ? argv[0] : path);
    if (r) {
        p_dprintf(2, "%s: %s\n", argv && argv[0] ? argv[0] : path, kstrerror(r));
        ux_release(up);
        ut_unlink(t);
        ut_free(t);
        proc_set_ux(p, 0);
        up_free(up);
        return r == -ENOENT ? 127 : 126;
    }
    exe_set(up, path);
    ux_thread_loop(t);
    return 0;
}

static long sys_wait4(struct uthread *t)
{
    int st = 0;
    int opt = (int)UARG2(t) & (PROC_WNOHANG | PROC_WUNTRACED | PROC_WCONTINUED);
    int tr;
    int r = ptr_n && ptr_has(proc_pid(t->p)) ? ptr_wait(t, (int)(long)UARG0(t), &st, opt, &tr)    /* a tracer (ux_ptrace.c) */
                                             : proc_wait((int)(long)UARG0(t), &st, opt);
    ptr_undead(t);                                      /* ux_ptrace.c: a tracer taken out of the core's wait (it restarts) */
    if (r > 0 && UARG1(t) && ucopy_out(t->up->mm, UARG1(t), &st, 4, 1)) return -EFAULT;
    if (r >= 0 && UARG3(t)) uzero(t->up->mm, UARG3(t), 144, 1);
    return r;
}

/* waitid(P_ALL 0 / P_PID 1 / P_PGID 2, id, siginfo, options): WEXITED is
 * implied; WNOWAIT leaves the child to be waited for again (Qt's forkfd peeks with it in its
 * SIGCHLD handler, then reaps by pid) */
static long sys_waitid(struct uthread *t)
{
    int type = (int)UARG0(t), id = (int)UARG1(t), st = 0;
    int pid = type == 0 ? -1 : type == 1 ? id : type == 2 ? -id : 0;
    if (!pid) return -EINVAL;
    int opt = (int)UARG3(t) & (PROC_WNOHANG | PROC_WUNTRACED | PROC_WCONTINUED | PROC_WNOWAIT), tr = 0;
    int r = ptr_n && ptr_has(proc_pid(t->p)) ? ptr_wait(t, pid, &st, opt, &tr) : proc_wait(pid, &st, opt);   /* ux_ptrace.c */
    ptr_undead(t);
    if (r < 0) return r;
    uint8_t si[128];
    memset(si, 0, sizeof si);
    if (r > 0) {
        int sig = st & 0x7F;
        put32(si, SIGCHLD);
        put32(si + 8, sig == 0 ? 1 : sig == 0x7F ? (tr ? 4 : 5) : (st & 0x80) ? 3 : 2);   /* CLD_EXITED/TRAPPED/STOPPED/DUMPED/KILLED */
        put32(si + 16, (uint32_t)r);
        put32(si + 24, sig == 0 ? (uint32_t)((st >> 8) & 0xFF) : sig == 0x7F ? (uint32_t)((st >> 8) & 0xFF) : (uint32_t)sig);
    }
    if (UARG2(t) && ucopy_out(t->up->mm, UARG2(t), si, sizeof si, 1)) return -EFAULT;
    return 0;
}

static long sys_dv_spawn(struct uthread *t)
{
    struct mm *mm = t->up->mm;
    char *buf = kmalloc(VFS_PATH_MAX + 128 * 1024);
    if (!buf) return -ENOMEM;
    char *path = buf, *tmp = buf + VFS_PATH_MAX;
    char **argv = 0, **envp = 0;
    long r;
    int e = ustr_in(mm, path, UARG0(t), VFS_PATH_MAX, 1);
    size_t total = 0;
    if (e <= 0) { r = e ? e : -ENOENT; goto out; }
    argv = ustrv_in(mm, UARG1(t), tmp, 128 * 1024, &total, &e);
    if (!argv) { r = e; goto out; }
    if (UARG2(t)) {
        envp = ustrv_in(mm, UARG2(t), tmp, 128 * 1024, &total, &e);
        if (!envp) { r = e; goto out; }
    }
    struct proc_spawn_opts o;
    memset(&o, 0, sizeof o);
    o.fd_in = o.fd_out = o.fd_err = -1;
    if (UARG3(t)) {
        int fds[3];
        if (ucopy_in(mm, fds, UARG3(t), sizeof fds, 1)) { r = -EFAULT; goto out; }
        o.fd_in = fds[0];
        o.fd_out = fds[1];
        o.fd_err = fds[2];
    }
    r = proc_spawn(path, argv, envp, &o);
out:
    strv_free(argv);
    strv_free(envp);
    kmfree(buf);
    return r;
}

/* CPU 0 only: processes, signals, blocking time */
/* mincore(addr, len, vec): every page of a mapped range counts as
 * resident (pages swapped out are brought back on touch anyway); -ENOMEM for
 * a hole, as Linux */
static long sys_mincore(struct uthread *t, uint64_t addr, uint64_t len, uint64_t uvec)
{
    struct mm *mm = t->up->mm;
    if (addr & 0xFFF) return -EINVAL;
    uint64_t end = addr + ((len + 0xFFF) & ~0xFFFull);
    if (end < addr || end > USER_TOP) return -ENOMEM;
    kspin_lock(&mm->lock);
    for (uint64_t a = addr; a < end;) {
        struct vma *v = mm_vma(mm, a);
        if (!v || v->start > a) { kspin_unlock(&mm->lock); return -ENOMEM; }
        a = v->end;
    }
    kspin_unlock(&mm->lock);
    uint8_t ones[256];
    memset(ones, 1, sizeof ones);
    for (uint64_t n = (end - addr) >> 12, o = 0; o < n;) {
        uint64_t k = n - o < sizeof ones ? n - o : sizeof ones;
        if (ucopy_out(mm, uvec + o, ones, (size_t)k, 1)) return -EFAULT;
        o += k;
    }
    return 0;
}

/* membarrier: QUERY, and PRIVATE_EXPEDITED (8) with its REGISTER (16):
 * every other CPU running this program is interrupted and has entered the
 * kernel before it returns (tlb_shootdown's IPI and wait), which orders memory
 * as Linux's IPI does */
static long sys_membarrier(struct uthread *t, int cmd, unsigned flags)
{
    if (flags) return -EINVAL;
    switch (cmd) {
    case 0: return 8 | 16;
    case 16: return 0;
    case 8: tlb_shootdown(t->up->mm); return 0;
    }
    return -EINVAL;
}

/* clock_settime(CLOCK_REALTIME) and settimeofday, for the
 * ring-3 ntpdate (user/net); the wall clock and the RTC (clock_set_time) */
static long sys_settime(struct uthread *t, uint64_t uts, int usec)
{
    int64_t ts[2];
    if (!uts) return usec ? 0 : -EFAULT;                 /* settimeofday(NULL, tz): nothing to set */
    if (ucopy_in(t->up->mm, ts, uts, 16, 1)) return -EFAULT;
    if (ts[0] < 0 || ts[1] < 0 || ts[1] >= (usec ? 1000000 : 1000000000)) return -EINVAL;
    return clock_set_time(ts[0], CLOCK_SRC_NTP);
}

/* reboot(2): RESTART and POWER_OFF/HALT are the kernel's safe shutdown
 * (power_request: the apps save, the disks are synced and flushed); the
 * Ctrl-Alt-Del switches are accepted and ignored */
static long sys_reboot(struct uthread *t)
{
    uint32_t m1 = (uint32_t)UARG0(t), m2 = (uint32_t)UARG1(t), cmd = (uint32_t)UARG2(t);
    if (m1 != 0xfee1deadu || (m2 != 672274793u && m2 != 85072278u && m2 != 369367448u && m2 != 537993216u))
        return -EINVAL;
    if (cmd == 0x01234567u) { klog(KLOG_NOTICE, "reboot: restart asked by pid %d", proc_self()); power_request(1); return 0; }
    if (cmd == 0x4321FEDCu || cmd == 0xCDEF0123u) { klog(KLOG_NOTICE, "reboot: power off asked by pid %d", proc_self()); power_request(0); return 0; }
    if (cmd == 0x89ABCDEFu || cmd == 0) return 0;
    return -EINVAL;
}

static long sys_proc(struct uthread *t, long nr)
{
    switch (nr) {
    case 227: return (int)UARG0(t) == 0 ? sys_settime(t, UARG1(t), 0) : -EINVAL;   /* clock_settime */
    case 164: return sys_settime(t, UARG0(t), 1);       /* settimeofday */
    case 169: return sys_reboot(t);                     /* reboot (/usr/bin/reboot) */
    case 27: return sys_mincore(t, UARG0(t), UARG1(t), UARG2(t));
    case 312: {                                         /* kcmp: KCMP_FILE of the caller's own files (Mesa: are two DRM fds one file?) */
        long me = proc_pid(t->p);
        if ((long)UARG0(t) != me || (long)UARG1(t) != me) return -EPERM;
        if ((int)UARG2(t) != 0) return -EINVAL;
        vfs_file *a = p_file((int)UARG3(t)), *b = p_file((int)UARG4(t));
        if (!a || !b) return -EBADF;
        return a == b ? 0 : (uintptr_t)a < (uintptr_t)b ? 1 : 2;
    }
    case 324: return sys_membarrier(t, (int)UARG0(t), (unsigned)UARG1(t));
    case 101: return sys_ptrace(t, (long)UARG0(t), (int)UARG1(t), UARG2(t), UARG3(t));      /* ux_ptrace.c (gdb, strace) */
    case 310: case 311:                                 /* process_vm_readv/writev (ux_ptrace.c) */
        return FENCED(t) ? -EPERM : ptr_vm_rw(t, (int)UARG0(t), UARG1(t), UARG2(t), UARG3(t), UARG4(t), UARG5(t), nr == 311);
    case 60: if (ptr_n) ptr_exit_event(t, ((int)UARG0(t) & 0xFF) << 8);
             t->exit_code = (int)UARG0(t); ux_thread_end(t);
    case 231: if (ptr_n) ptr_exit_event(t, ((int)UARG0(t) & 0xFF) << 8);
              ux_group_exit(t, ((int)UARG0(t) & 0xFF) << 8);
    case 56: return ux_clone(t, UARG0(t), UARG1(t), UARG2(t), UARG3(t), UARG4(t));
    case 57: return ux_clone(t, SIGCHLD, 0, 0, 0, 0);
    case 58: return ux_clone(t, CLONE_VM | CLONE_VFORK | SIGCHLD, 0, 0, 0, 0);
    case 435: return -ENOSYS;                           /* clone3: glibc falls back to clone */
    case 434: return -ENOSYS;                           /* pidfd_open: GLib and Qt fall back to SIGCHLD */
    case 59: return ux_execve(t, UARG0(t), UARG1(t), UARG2(t));
    case 61: return sys_wait4(t);
    case 247: return sys_waitid(t);
    case 63: return sys_uname(t);
    case 62: return (int)UARG1(t) < 0 || (int)UARG1(t) >= 32 ? -EINVAL : ptr_kill(t, (int)(long)UARG0(t), (int)UARG1(t));
    case 200: return sys_tgkill(t, -1, (int)UARG0(t), (int)UARG1(t));
    case 234: return sys_tgkill(t, (int)UARG0(t), (int)UARG1(t), (int)UARG2(t));
    /* rt_tgsigqueueinfo (Chromium and Electron raise a crash's signal again with it); wine-sync: the siginfo is kept */
    case 297: return sys_sigqueue(t, (int)UARG0(t), (int)UARG1(t), (int)UARG2(t), UARG3(t));
    case 129: return sys_sigqueue(t, -1, (int)UARG0(t), (int)UARG1(t), UARG2(t));       /* rt_sigqueueinfo (wine-sync) */
    case 135: return sys_personality(t, (uint32_t)UARG0(t));                            /* wine-sync */
    case 154: return sys_modify_ldt(t, (int)UARG0(t), UARG1(t), UARG2(t));              /* wine-sync */
    case 303: return -EOPNOTSUPP;                       /* name_to_handle_at: no file handles, as overlayfs says */
    case 125: case 126: {                               /* capget, capset: root, with every capability; dropping them is accepted, not done */
        uint32_t h[2], d[6] = { ~0u, ~0u, 0, 0x1FFu, 0x1FFu, 0 };
        if (ucopy_in(t->up->mm, h, UARG0(t), 8, 1)) return -EFAULT;
        int one = h[0] == 0x19980330u, two = h[0] == 0x20071026u || h[0] == 0x20080522u;
        if (!one && !two) {
            h[0] = 0x20080522u;
            if (ucopy_out(t->up->mm, UARG0(t), h, 4, 1)) return -EFAULT;
            return nr == 125 && !UARG1(t) ? 0 : -EINVAL;
        }
        if (nr == 126) return h[1] && (int)h[1] != proc_pid(t->p) && (int)h[1] != t->tid ? -EPERM : 0;
        return UARG1(t) && ucopy_out(t->up->mm, UARG1(t), d, one ? 12 : 24, 1) ? -EFAULT : 0; }
    case 13: return sys_sigaction(t);
    case 15: return sys_sigreturn(t);
    case 131: return sys_sigaltstack(t);
    case 127: {
        uint64_t m = pending_mask(t) & t->sigmask;
        return ucopy_out(t->up->mm, UARG0(t), &m, 8, 1) ? -EFAULT : 0; }
    case 130: return sys_sigsuspend(t, UARG0(t));
    case 34: return sys_sigsuspend(t, 0);
    case 35: return sys_nanosleep(t, UARG0(t), UARG1(t), 0, 1);
    case 219: return ptr_restart_sleep(t);             /* restart_syscall: a sleep a ptrace stop cut short (ux_ptrace.c) */
    case 36: return sys_getitimer(t, (int)UARG0(t), UARG1(t));      /* ux_itimer.c */
    case 37: return sys_alarm(t, (uint32_t)UARG0(t));
    case 38: return sys_setitimer(t, (int)UARG0(t), UARG1(t), UARG2(t));
    case 230: return sys_nanosleep(t, UARG2(t), UARG3(t), (UARG1(t) & 1) != 0, (int)UARG0(t));
    case 24: task_yield(); return 0;
    case 318: return sys_getrandom(t);
    case 109: return p_setpgid((int)UARG0(t), (int)UARG1(t));
    case 121: case 111: case 124: return p_getpgrp();
    case 112: return p_setsid();                        /* setsid */
    case 95: return (long)p_umask((uint32_t)UARG0(t) & 0777);
    case 99: return sys_sysinfo(t);
    case 98: {
        uint8_t ru[144];
        memset(ru, 0, sizeof ru);
        uint64_t us = proc_cpu_ns(t) / 1000;
        put64(ru, us / 1000000);
        put64(ru + 8, us % 1000000);
        /* the resident size now, the nearest the mm keeps to Linux's peak.  0 made mimalloc's
         * peak 0, so Bun's v8.getHeapStatistics().heap_size_limit (min(peak * 10, totalmem)) was 0 and npm's packument cache
         * (lru-cache */
        if ((int)UARG0(t) != -1 && t->up->mm) put64(ru + 32, t->up->mm->rss * 4);
        return ucopy_out(t->up->mm, UARG1(t), ru, sizeof ru, 1) ? -EFAULT : 0; }
    case 100: {
        if (UARG0(t)) {
            uint64_t tm[4] = { proc_cpu_ns(t) / 10000000ull, 0, 0, 0 };
            if (ucopy_out(t->up->mm, UARG0(t), tm, sizeof tm, 1)) return -EFAULT;
        }
        return (long)(clock_ms() / 10); }
    case 143: case 309: {                               /* sched_getparam: priority 0; getcpu: CPU 0 node 0 */
        uint32_t z = 0;
        uint64_t a = nr == 143 ? UARG1(t) : UARG0(t);
        if (a && ucopy_out(t->up->mm, a, &z, 4, 1)) return -EFAULT;
        if (nr == 309 && UARG1(t) && ucopy_out(t->up->mm, UARG1(t), &z, 4, 1)) return -EFAULT;
        return 0; }
    case 157: {
        if ((int)UARG0(t) == 15) {                      /* PR_SET_NAME */
            char nm[16] = "";
            if (ustr_in(t->up->mm, nm, UARG1(t), sizeof nm, 1) == -EFAULT) return -EFAULT;
            nm[15] = 0;
            struct tname *n = &tnames[(unsigned)t->tid & 1023];
            n->pid = proc_pid(t->p);
            n->tid = t->tid;
            memcpy(n->nm, nm, sizeof nm);
            if (t == t->up->main && !strncmp(proc_name(t->p), "firefox", 7) && !FENCED(t)) role_set(proc_pid(t->p), nm);   /* its role, in the log */
            return 0;
        }
        /* DUMPABLE, NO_NEW_PRIVS, GET_SECCOMP, CHILD_SUBREAPER: accepted */
        if ((int)UARG0(t) == 1) return UARG1(t) > 64 ? -EINVAL : pdeath_set(t->up, (int)UARG1(t));    /* PR_SET_PDEATHSIG */
        if ((int)UARG0(t) == 4 || (int)UARG0(t) == 38 || (int)UARG0(t) == 36) return 0;
        if ((int)UARG0(t) == 3) return 1;
        if ((int)UARG0(t) == 21 || (int)UARG0(t) == 39) return 0;
        if ((int)UARG0(t) == 22) return cage_filter(t, UARG1(t), UARG2(t));     /* PR_SET_SECCOMP */
        if ((int)UARG0(t) == 2) {                       /* PR_GET_PDEATHSIG */
            uint32_t z = (uint32_t)pdeath_of(t->up);
            return ucopy_out(t->up->mm, UARG1(t), &z, 4, 1) ? -EFAULT : 0;
        }
        if ((int)UARG0(t) == 16) {
            char nm[16];
            strlcpy(nm, tname_of(t), sizeof nm);
            return ucopy_out(t->up->mm, UARG1(t), nm, 16, 1) ? -EFAULT : 0;
        }
        return -EINVAL; }
    case 105: case 106: case 113: case 114: case 116: case 117: case 119: return 0;   /* set*id, setgroups as root */
    case 251: case 252: return 0;                       /* ioprio_set, ioprio_get: no class (disk requests have no priorities) */
    case 115: return 0;                                 /* getgroups: none */
    case 118: case 120: {                               /* getres[ug]id: 0 0 0 */
        uint32_t z = 0;
        if (ucopy_out(t->up->mm, UARG0(t), &z, 4, 1) || ucopy_out(t->up->mm, UARG1(t), &z, 4, 1) ||
            ucopy_out(t->up->mm, UARG2(t), &z, 4, 1)) return -EFAULT;
        return 0; }
    case 1024: return sys_dv_spawn(t);
    }
    return NEED;
}

/* a call that a handler with SA_RESTART lets go on, as Linux: also the sockets' calls (accept, send, recv, sendmsg, recvmsg, accept4) and waitid, but not on a
 * socket with a time limit, whose limit would begin again */
static int sock_limited(int fd, int sends);
static int call_restarts(long nr);
static int restartable(struct uthread *t, long nr)          /* in t's own task: the number is looked up in the program that runs */
{
    int sock = (nr >= 43 && nr <= 47) || nr == 288 || nr == 0 || nr == 1 || nr == 19 || nr == 20;
    return call_restarts(nr) && !(sock && sock_limited((int)UARG0(t), nr == 1 || nr == 20 || nr == 44 || nr == 46));
}
static int call_restarts(long nr)
{
    return (nr >= 43 && nr <= 47) || nr == 288 || nr == 247 || nr == 0 || nr == 1 || nr == 19 || nr == 20 || nr == 17 || nr == 18 || nr == 61 || nr == 2 ||
           nr == 257 || nr == 16 || (nr == 202) || nr == 449 || nr == 72 || nr == 73;     /* F_SETLKW and flock wait (ux_lock.c lk_wait) */
}

static void ux_syscall_body(struct uthread *t, long nr);
static void ln_note(struct uthread *t, int fd);

/* what each Linux thread is waiting in (/proc/dvsys), for a
 * program that hangs: a slot per thread (tid mod 512), filled on entry and
 * cleared on return */
static struct ux_insys { int pid, tid; long nr; uint64_t a0, a1, a2, t0; char comm[16]; } ux_insys[512];

static void insys_gone(int tid)                 /* exit(2) never returns to clear its slot */
{
    struct ux_insys *in = &ux_insys[(unsigned)tid & 511];
    if (in->tid == tid) in->nr = -1;
}

/* system calls CPU 0 handled, by number, since the last /proc/cpustat read */
static uint32_t sc_count[512];
static uint64_t sc_us[512];
static int sc_text(char *b, size_t cap)
{
    int l = ksnprintf(b, cap, "system calls on CPU 0 (nr count cpu-ms):");
    for (int k = 0; k < 12; k++) {
        int best = -1;
        for (int i = 0; i < 512; i++) if (sc_count[i] && (best < 0 || sc_us[i] > sc_us[best])) best = i;
        if (best < 0) break;
        l += ksnprintf(b + l, cap - (size_t)l, " %d:%u:%llu", best, sc_count[best], (unsigned long long)(sc_us[best] / 1000));
        sc_count[best] = 0;
    }
    memset(sc_count, 0, sizeof sc_count);
    memset(sc_us, 0, sizeof sc_us);
    l += ksnprintf(b + l, cap - (size_t)l, "\n");
    return l;
}

static ssize_t insys_text(char *b, size_t cap)
{
    uint64_t now = clock_ms();
    int l = ksnprintf(b, cap, "  pid   tid comm             nr  arg0             arg1             arg2              ms\n");
    for (int i = 0; i < 512 && (size_t)l + 120 < cap; i++) {
        struct ux_insys *x = &ux_insys[i];
        if (x->tid && x->nr >= 0)
            l += ksnprintf(b + l, cap - (size_t)l, "%5d %5d %-15s %4ld %016llx %016llx %016llx %llu\n", x->pid, x->tid,
                           x->comm, x->nr, (unsigned long long)x->a0, (unsigned long long)x->a1,
                           (unsigned long long)x->a2, (unsigned long long)(now - x->t0));
    }
    return l;
}

/* the names Firefox's processes give their main threads ("GPU Process", "Web Content", ...) */
static struct { int pid; char nm[16]; } roles[64];
static void role_set(int pid, const char *nm)
{
    int k = -1;
    for (int i = 0; i < 64; i++) if (roles[i].pid == pid) { k = i; break; }
    if (k >= 0 && !strcmp(roles[k].nm, nm)) return;
    for (int i = 0; i < 64 && k < 0; i++) {
        int live = 0;
        for (struct uproc *up = ux_all; up && roles[i].pid && !live; up = up->next_all)
            live = up->p && proc_pid(up->p) == roles[i].pid && !up->exiting;
        if (!live) k = i;
    }
    if (k < 0) k = pid & 63;
    roles[k].pid = pid;
    strlcpy(roles[k].nm, nm, sizeof roles[k].nm);
    klog(KLOG_INFO, "linux: pid %d is \"%s\"", pid, nm);
}
static const char *role_of(int pid)
{
    for (int i = 0; i < 64; i++) if (roles[i].pid == pid) return roles[i].nm;
    return "";
}

/* what each Linux program's threads are doing now, for the cpu0 report
 * and /proc/cpustat: "pid 100 firefox 31 thr: futex 22, poll 4, user 2, read 1;
 * main: poll(7) 3 ms, fd/arg 7f..." (a hang shows as a main thread stuck in one call) */
static int procs_text(char *b, size_t cap)
{
    int l = 0, np = 0;
    uint64_t now = clock_ms();
    for (struct uproc *up = ux_all; up && (size_t)l + 200 < cap && np < 12; up = up->next_all) {
        if (!up->mm || up->exiting) continue;
        np++;
        int nr_[8], cnt[8], nk = 0, nthr = 0, user = 0, parked = 0;
        for (struct uthread *u = up->threads; u; u = u->next) {
            nthr++;
            struct ux_insys *x = &ux_insys[(unsigned)u->tid & 511];
            int nr = x->tid == u->tid ? (int)x->nr : -1;
            if (u->parked) { parked++; continue; }
            if (nr < 0) { user++; continue; }
            int k = 0;
            while (k < nk && nr_[k] != nr) k++;
            if (k == nk && nk < 8) { nr_[nk] = nr; cnt[nk] = 0; nk++; }
            if (k < nk) cnt[k]++;
        }
        l += ksnprintf(b + l, cap - (size_t)l, "procs: pid %d %s%s%s%s %d thr: parked %d, user/ready %d", proc_pid(up->p),
                       proc_name(up->p), *role_of(proc_pid(up->p)) ? " (" : "", role_of(proc_pid(up->p)),
                       *role_of(proc_pid(up->p)) ? ")" : "", nthr, parked, user);
        for (int k = 0; k < nk; k++) l += ksnprintf(b + l, cap - (size_t)l, ", sys%d x%d", nr_[k], cnt[k]);
        struct uthread *m = up->main;
        if (m) {
            struct ux_insys *x = &ux_insys[(unsigned)m->tid & 511];
            if (x->tid == m->tid && x->nr >= 0)
                l += ksnprintf(b + l, cap - (size_t)l, "; main tid %d in sys%ld %llu ms (%llx %llx %llx)", m->tid, x->nr,
                               (unsigned long long)(now - x->t0), (unsigned long long)x->a0, (unsigned long long)x->a1,
                               (unsigned long long)x->a2);
            else if (m->parked)
                l += ksnprintf(b + l, cap - (size_t)l, "; main tid %d parked (%s %llx)", m->tid, m->pk_sleep ? "sleep" : "futex",
                               (unsigned long long)m->pk_uaddr);
            else l += ksnprintf(b + l, cap - (size_t)l, "; main tid %d in user mode", m->tid);
        }
        l += ksnprintf(b + l, cap - (size_t)l, "\n");
    }
    return l;
}

static void ux_syscall(struct uthread *t)
{
    long nr = (long)t->regs.rax;
    if (ptr_n && ptr_sys_enter(t, &nr)) {               /* traced: the syscall-enter stop; the tracer skipped the call (ux_ptrace.c) */
        ptr_sys_exit(t, -1);
        return;
    }
    struct ux_insys *in = &ux_insys[(unsigned)t->tid & 511];
    in->nr = -1;
    in->pid = proc_pid(t->p);
    in->tid = t->tid;
    strlcpy(in->comm, proc_name(t->p), sizeof in->comm);
    in->a0 = UARG0(t);
    in->a1 = UARG1(t);
    in->a2 = UARG2(t);
    in->t0 = clock_ms();
    in->nr = nr;
    if (nr == 0 || nr == 1 || nr == 16) ln_kk[nr == 16 ? 2 : nr][ln_kk_kind((int)in->a0)]++;     /* smp-linux: which ones still take the lock */
    uint64_t c0 = task_cpu_self_us();
    int tr = trc_mine(t);
    uint64_t k = tr ? clock_ns() : 0, ka[3] = { in->a0, in->a1, in->a2 };
    ux_syscall_body(t, nr);
    if (tr) trc_k(t, (int)nr, k, ka, (int64_t)t->regs.rax);
    if (nr >= 0 && nr < 512) { sc_count[nr]++; sc_us[nr] += task_cpu_self_us() - c0; }
    if (in->tid == t->tid) in->nr = -1;
    if (ptr_n) ptr_sys_exit(t, nr);                     /* the syscall-exit stop, a single step's trap (ux_ptrace.c) */
}

static void ux_syscall_body(struct uthread *t, long nr)
{
    t->restart_nr = -1;
    int a0 = (int)UARG0(t), a1 = (int)UARG1(t);
    ask_changed(t, nr, a1);                             /* before and after: nothing may look at a number that is being given away */
    struct pfile *pin = 0;
    struct usock *so = 0;
    long r = ln_tc_run(t, nr);                          /* smp-net 2: the rest of a send a lane began (ux_lane.c); NEED nearly always */
    if (r == NEED) r = ln_so_enter(t, nr, &so);         /* smp-net 3: one send call at a time on a stream socket; NEED: go on */
    if (r == NEED) r = FENCED(t) ? fence_call(t, nr, &pin) : CAGED(t) ? cage_call(t, nr) : NEED;
    if (r == NEED) r = sys_fast(t, nr, 0);
    if (r == NEED) r = sys_proc(t, nr);
    if (r == NEED) r = ux_sys_event(t, nr);
    if (r == NEED) r = ux_sys_sock(t, nr);
    if (r == NEED) r = ux_sys_file(t, nr);
    if (r == NEED) {
        r = nr == DV_SYS_FENCE ? fence_sys(t) : -ENOSYS;
        if (nr >= 0 && nr < 512 && !(nosys_seen[nr >> 3] & (1u << (nr & 7)))) {
            nosys_seen[nr >> 3] |= (uint8_t)(1u << (nr & 7));
            klog(KLOG_INFO, "linux: pid %d (%s): system call %ld not implemented", proc_pid(t->p),
                 proc_name(t->p), nr);
        }
    }
    if (so) ln_so_leave(t, so);                         /* smp-net 3: the send call is over */
    ask_changed(t, nr, a1);
    if ((nr < 2 || (nr >= 44 && nr <= 47) || nr == 232 || nr == 281) && r != -EBADF) ln_note(t, a0);     /* smp-linux: epolls too; smp-net: recvmsg */
    if (pin) proc_pfile_put(pin);
    fence_used(t);
    if (nr == 15 || (nr == 59 && r == 0)) {
        if (nr == 59) t->regs.rax = 0;
        if (nr == 59 && ptr_n) ptr_exec(t);             /* traced: PTRACE_EVENT_EXEC or a SIGTRAP (ux_ptrace.c) */
        return;
    }
    if (ln_mine(t)) t->pk_uaddr = 0;
    t->regs.rax = (uint64_t)r;
    if (r == -EINTR && restartable(t, nr)) t->restart_nr = nr | (nr == 202 && pi_lock_op((int)UARG1(t)) ? RS_ALWAYS : 0);
}

/* -------------------------------------------------------------- the K loop */
/* sweep3: one call or page fault that took more than half a second of CPU 0's time (as task.c's "ran N ms without
 * yielding").  the test PC: the call's number and its first three
 * numbers (no text, no file names), at most every 10 s */
static uint64_t slow_said_ms;                           /* at file level: lkcompat */
static void slow_trap(struct uthread *t, int v, long nr, const uint64_t *a, uint64_t used)
{
    uint64_t now = clock_ms();
    if (slow_said_ms && now - slow_said_ms < 10000) return;
    slow_said_ms = now;
    if (v == UV_SYSCALL)
        klog(KLOG_WARN, "linux: pid %d (%s) tid %d: system call %ld (%llx %llx %llx) took %llu ms of CPU 0's time", proc_pid(t->p),
             proc_name(t->p), t->tid, nr, (unsigned long long)a[0], (unsigned long long)a[1], (unsigned long long)a[2],
             (unsigned long long)(used / 1000));
    else
        klog(KLOG_WARN, "linux: pid %d (%s) tid %d: %s %llx took %llu ms of CPU 0's time", proc_pid(t->p), proc_name(t->p), t->tid,
             v == 14 ? "a page fault at" : "trap", (unsigned long long)(v == 14 ? a[0] : (uint64_t)v), (unsigned long long)(used / 1000));
}

/* the frame pool's 200 rounds of reclaim (4 s) or vm_fault's 50 quick
 * tries of a file read that the kernel's own memory failed, then the end.  Memory that is short for a moment comes back (the
 * OOM killer ends a program in the background, the file systems give their caches back, the kernel's heap gets frames back).
 * So the thread waits UX_OOMW_PAUSE ms and runs the instruction again, which faults again; it is ended only after UX_OOMW_MS
 * with no memory.  Said at once and every 10 s while it lasts, and at the end; behind the fence without name or address.
 * By (pid, tid): a wait that had a fault go through since (no failure for 10 s) begins again at 0.  At file level with names
 * of their own (a new static local renumbers linux.c's). */
#define UX_OOMW_MS    120000
#define UX_OOMW_PAUSE 100
#define UX_OOMW_SLOTS 32
static struct { int pid, tid; uint64_t first, last; } ux_oomw[UX_OOMW_SLOTS];
static uint64_t ux_oomw_said;
static unsigned ux_oomw_next;
/* -ENOMEM from a fault of t: 1 it waited (return to user mode: the fault comes again), 0 it has waited long enough */
static int ux_oom_wait(struct uthread *t)
{
    if (t->dead || t->up->exiting || (*proc_sigpend_ptr(t->p) & (1u << SIGKILL))) return 1;     /* it ends anyway: no wait */
    uint64_t now = clock_ms();
    int pid = proc_pid(t->p), k = -1;
    for (int i = 0; i < UX_OOMW_SLOTS && k < 0; i++) if (ux_oomw[i].pid == pid && ux_oomw[i].tid == t->tid) k = i;
    if (k < 0 || now - ux_oomw[k].last > 10000) {
        if (k < 0) k = (int)(ux_oomw_next++ % UX_OOMW_SLOTS);
        ux_oomw[k].pid = pid;
        ux_oomw[k].tid = t->tid;
        ux_oomw[k].first = now;
    }
    ux_oomw[k].last = now;
    uint64_t waited = now - ux_oomw[k].first;
    int end = waited >= UX_OOMW_MS;
    if (end || !ux_oomw_said || now - ux_oomw_said >= 10000) {
        uint64_t tot, fr, used, st, sf, lim = pm_limit_pages(), cache = vm_cache_pages();
        pm_stats(&tot, &fr, &used);
        swap_totals(&st, &sf);
        char who[80];
        if (FENCED(t)) ksnprintf(who, sizeof who, "pid %d (behind the fence) tid %d", pid, t->tid);
        else ksnprintf(who, sizeof who, "pid %d (%s) tid %d at %llx", pid, proc_name(t->p), t->tid, (unsigned long long)t->cr2);
        ux_oomw_said = now;
        klog(KLOG_ERR, "oom: %s: a page fault found no memory; %s (%llu s): RAM free %llu MiB, file pages %llu MiB, "
             "swap free %llu MiB, kernel's own free %llu MiB", who, end ? "ended after waiting" : "waits and tries again",
             (unsigned long long)(waited / 1000), (unsigned long long)((lim > used ? lim - used : 0) >> 8),
             (unsigned long long)(cache >> 8), (unsigned long long)(sf >> 8), (unsigned long long)(mem_arena_free() >> 20));
    }
    if (end) { ux_oomw[k].pid = 0; return 0; }
    task_sleep_ms(UX_OOMW_PAUSE);
    return 1;
}

static void ux_trap(struct uthread *t, int v)
{
    uint64_t t0 = task_cpu_self_us();                   /* the CPU's time, not the wait's (was clock_us) */
    uint64_t w0 = clock_us();                           /* slow_trap: and the wait's, to tell a busy call from a long wait */
    long snr = v == UV_SYSCALL ? (long)t->regs.rax : -1;                                      /* sweep3: slow_trap */
    uint64_t sa[3] = { v == UV_SYSCALL ? UARG0(t) : t->cr2, v == UV_SYSCALL ? UARG1(t) : 0, v == UV_SYSCALL ? UARG2(t) : 0 };
    if (v == UV_SYSCALL) {
        ux_syscall(t);
    } else if (v == 14) {
        int tr = trc_mine(t);
        uint64_t k = tr ? clock_ns() : 0, ka[3] = { t->cr2, t->regs.err, 0 };
        int r = vm_fault(t->up->mm, t->cr2, (uint32_t)t->regs.err, 1);
        if (tr) trc_k(t, -14, k, ka, r);
        if (r == -ENOMEM) {
            if (!ux_oom_wait(t)) ux_fatal(t, SIGKILL);  /* waits, and runs the instruction again */
        } else if (r == -ENXIO) {
            ux_fault(t, SIGBUS, 2, t->cr2);                 /* BUS_ADRERR: past the end of a memfd */
        } else if (r) {
            ux_fault(t, SIGSEGV, (t->regs.err & 1) ? 2 : 1, t->cr2);
        }
    } else if (v == 0x20 || v == 0x28 || v == UV_IPI || v == UV_TICK || v == UV_WDTIMER) {
        if (sched_ap_count() > 0) {
            fpu_save_here(t);
            sched_enqueue(t);
            return;
        }
        if (clock_us() - t->slice_us >= 4000) {
            task_yield();
            t->slice_us = clock_us();
        }
        return;
    } else if (v == 6) {
        ux_fault(t, SIGILL, 2, t->regs.rip);
    } else if (v == 0 || v == 16 || v == 19) {
        ux_fault(t, SIGFPE, 1, t->regs.rip);
    } else if (v == 13 && t->regs.rip == PTR_PARK_AT) {
        return;                                         /* stopped by its tracer: ux_check waits again (ux_ptrace.c) */
    } else if (v == 13 && t->regs.err == 0x1A) {        /* int3: the IDT's gates are DPL 0, so a program's int3 comes as a #GP of gate 3 */
        uint8_t op[2] = { 0, 0 };
        ucopy_in(t->up->mm, op, t->regs.rip, 2, 1);
        t->regs.rip += op[0] == 0xCD ? 2 : 1;           /* past it, as Linux: a debugger takes 1 off */
        ux_fault(t, SIGTRAP, 0x80, 0);                  /* SI_KERNEL: a breakpoint */
    } else if (v == 1 || v == 3) {
        ux_fault(t, SIGTRAP, v == 1 ? 2 : 0x80, t->regs.rip);   /* TRAP_TRACE: a single step */
    } else if (v == 17) {
        ux_fault(t, SIGBUS, 1, t->regs.rip);
    } else {
        ux_fault(t, SIGSEGV, 0x80, 0);
    }
    uint64_t used = task_cpu_self_us() - t0;
    t->sys_us += used;
    /* sweep3; a call busy at least a quarter of the time it took.  A wait with no timeout that is woken now and then and looks
     * again (sshd's ppoll on its listening socket: "took 587 ms of CPU 0's time" over an hour or more) costs a little at each
     * wake, all of it said at once when the call returns: no warning */
    uint64_t wall = clock_us() - w0;
    if (t0 && used >= 500000 && used < 3600000000ull && used * 4 >= wall) slow_trap(t, v, snr, sa, used);
}

/* ux_thread_loop, each thread's K loop, is the core's
 * (uxcore.c): it calls ux_check, ux_trap and put_ts through the module's
 * ops (linux_mod.c), so no thread lives inside this code between calls. */

/* -------------------------------------------------------------- /proc/self */
static int maps_text(char *b, size_t cap)
{
    struct uthread *t = ux_cur();
    struct proc *p = proc_cur();
    struct uproc *up = p ? proc_ux(p) : 0;
    (void)t;
    if (!up || !up->mm) return 0;
    struct mm *mm = up->mm;
    int o = 0;
    kspin_lock(&mm->lock);
    for (struct vma *v = mm->vmas; v && (size_t)o + 100 < cap; v = v->next) {
        const char *name = v->flags & VM_STACK ? "[stack]" : v->flags & VM_HEAP ? "[heap]" : "";
        o += ksnprintf(b + o, cap - (size_t)o, "%012llx-%012llx %c%c%c%c 00000000 00:00 0          %s\n",
                       (unsigned long long)v->start, (unsigned long long)v->end, v->prot & PROT_READ ? 'r' : '-',
                       v->prot & PROT_WRITE ? 'w' : '-', v->prot & PROT_EXEC ? 'x' : '-',
                       v->flags & VM_SHARED ? 's' : 'p', name);
    }
    kspin_unlock(&mm->lock);
    return o;
}

static int status_text(char *b, size_t cap)
{
    struct proc *p = proc_cur();
    if (!p) return 0;
    struct uproc *up = proc_ux(p);
    uint64_t rss = up && up->mm ? up->mm->rss * 4 : 0, sw = up && up->mm ? up->mm->swapped * 4 : 0;
    return ksnprintf(b, cap, "Name:\t%s\nState:\tR (running)\nTgid:\t%d\nPid:\t%d\nPPid:\t%d\nUid:\t0\t0\t0\t0\n"
                     "Gid:\t0\t0\t0\t0\nVmRSS:\t%8llu kB\nVmSwap:\t%8llu kB\nThreads:\t%d\n",
                     proc_name(p), proc_pid(p), proc_pid(p), proc_ppid(p), (unsigned long long)rss,
                     (unsigned long long)sw, up ? up->nthreads : 1);
}

/* /proc/<pid>/{stat,status,comm}, /proc/<pid>/task/<tid>/..., /proc/self/{stat,comm} and
 * /proc/thread-self/....  Like Linux, /proc/<tid> answers for any thread (not listed, but there).
 * libdispatch (Telegram's crl) opens /proc/<tid>/stat of each registered worker thread every
 * second to count the runnable ones, and traps (UD2, "workq: registered worker exited
 * prematurely") when the open fails.  The text is made at open (a snapshot per open file). */
struct ptext { size_t n, pos; char t[]; };
static ssize_t pt_read(void *o, void *buf, size_t n, int ff)
{
    (void)ff;
    struct ptext *x = o;
    size_t c = x->pos < x->n ? x->n - x->pos : 0;
    if (c > n) c = n;
    memcpy(buf, x->t + x->pos, c);
    x->pos += c;
    return (ssize_t)c;
}
static int64_t pt_seek(void *o, int64_t off, int whence)
{
    struct ptext *x = o;
    int64_t base = whence == SEEK_SET ? 0 : whence == SEEK_CUR ? (int64_t)x->pos : whence == SEEK_END ? (int64_t)x->n : -1;
    if (base < 0 || base + off < 0) return -EINVAL;
    x->pos = (size_t)(base + off);
    return (int64_t)x->pos;
}
static int pt_poll(void *o) { (void)o; return KP_IN | KP_RDNORM; }
static int pt_stat(void *o, struct vfs_stat *st) { (void)o; st->mode = S_IFREG | 0444; st->nlink = 1; st->size = 0; return 0; }
static void pt_release(void *o) { kmfree(o); }
/* /proc/PID/oom_score_adj takes the number and forgets it (the kernel picks by size alone): Chromium writes it for each process it starts */
static ssize_t pt_drop(void *o, const void *buf, size_t n, int ff) { (void)o; (void)buf; (void)ff; return (ssize_t)n; }
static const struct kobj_ops poom_ops = {
    .name = "proc", .read = pt_read, .write = pt_drop, .poll = pt_poll, .stat = pt_stat, .seek = pt_seek, .release = pt_release,
};
static const struct kobj_ops ptext_ops = {
    .name = "proc", .read = pt_read, .poll = pt_poll, .stat = pt_stat, .seek = pt_seek, .release = pt_release,
};

static struct uthread *tid_find(int tid)
{
    for (struct uproc *up = ux_all; up; up = up->next_all)
        if (up->p) for (struct uthread *u = up->threads; u; u = u->next) if (u->tid == tid) return u;
    return 0;
}
static int num_at(const char **q)
{
    int n = 0;
    if (**q < '0' || **q > '9') return -1;
    while (**q >= '0' && **q <= '9' && n < 10000000) n = n * 10 + (*(*q)++ - '0');
    return n;
}
/* 1: a file of ours (*u the thread, *whole the process view, *what its name); 2: one of our
 * directories (*what "task" for the list of threads, else ""); 0: not ours */
static const char *const pfiles[] = { "stat", "status", "comm", "statm", "smaps_rollup" };   /* a thread's: the first four */
static int proc_path(const char *abs, struct uthread **ut, int *whole, const char **what)
{
    if (strncmp(abs, "/proc/", 6)) return 0;
    const char *q = abs + 6;
    struct uthread *self = ux_cur(), *u;
    int w = 1;
    if (!strncmp(q, "self", 4) && (q[4] == '/' || !q[4])) { u = self && self->up->main ? self->up->main : self; q += 4; }
    else if (!strncmp(q, "thread-self", 11) && (q[11] == '/' || !q[11])) { u = self; w = 0; q += 11; }
    else { int n = num_at(&q); u = n > 0 && (*q == '/' || !*q) ? tid_find(n) : 0; }
    if (!u) return 0;
    *ut = u; *whole = w; *what = "";
    if (!*q) return 2;
    q++;
    if (!strcmp(q, "fd") && self && u->up == self->up) { *what = "fd"; return 2; }   /* its own only; /proc/self/fd/N is do_open's */
    if (!strncmp(q, "task", 4) && (q[4] == '/' || !q[4])) {
        *what = "task";
        q += 4;
        if (!*q) return 2;
        q++;
        int m = num_at(&q);
        struct uthread *x = u->up->threads;
        while (x && x->tid != m) x = x->next;
        if (!x || (*q && *q != '/')) return 0;
        *ut = u = x;
        *whole = w = 0;
        *what = "";
        if (!*q) return 2;
        q++;
    }
    for (int i = 0; i < 4 + w; i++)
        if (!strcmp(q, pfiles[i])) { *what = pfiles[i]; return 1; }
    return 0;
}

/* what a program has in RAM, by kind, in pages, from its page tables (mm->lock held meanwhile).
 * files_only: just the shared and the file mappings, all that statm needs (rss is counted as it goes) */
struct muse { uint64_t anon, cow, fpriv, fshared, shm, dev, pss_b; };
/* sweep3: a has no page table (pte_walk gave 0): where that empty stretch ends, 2 MiB, 1 GiB or 512 GiB (as vm.c's
 * pt_hole_end).  Chromium's and V8's reservations of a TiB were gone over 2 MiB at a time for each look at statm */
static uint64_t ux_hole_end(struct mm *mm, uint64_t a)
{
    uint64_t e = mm->pml4[(a >> 39) & 511];
    if (!(e & PTE_P)) return (a | ((1ull << 39) - 1)) + 1;
    e = ((const uint64_t *)(uintptr_t)(e & PTE_ADDR))[(a >> 30) & 511];
    if (!(e & PTE_P)) return (a | ((1ull << 30) - 1)) + 1;
    return (a | 0x1FFFFFull) + 1;
}
static void mm_use(struct mm *mm, struct muse *m, int files_only)
{
    memset(m, 0, sizeof *m);
    kspin_lock(&mm->lock);
    for (struct vma *v = mm->vmas; v; v = v->next) {
        if (files_only && !v->file && !(v->flags & VM_SHARED)) continue;
        int cache = v->file && (v->file->ops == vm_vfile_clean || v->file->ops == &xi_vops);   /* xi: a copied program image, as Linux counts it (a file) */
        uint64_t *pt = 0, pt_at = 1;                    /* the page table of the 2 MiB that pt_at begins (1: none) */
        for (uint64_t a = v->start; a < v->end; a += PAGE_SIZE) {
            if ((a & ~0x1FFFFFull) != pt_at) {          /* one walk from the top for each 2 MiB, not for each page: a 27 GB program */
                uint64_t *pte = pte_walk(mm, a, 0);     /* held CPU 0 and the kernel's lock for 170 ms (Task Manager, every 5 s) */
                if (!pte) { pt_at = 1; a = ux_hole_end(mm, a) - PAGE_SIZE; continue; }      /* no table: past the empty stretch */
                pt = pte - ((a >> 12) & 511);
                pt_at = a & ~0x1FFFFFull;
            }
            uint64_t *pte = &pt[(a >> 12) & 511];
            if (!(*pte & PTE_P)) continue;
            struct frame *f = pm_frame(*pte & PTE_ADDR);
            if (!f) { m->dev++; continue; }
            uint32_t users = f->ref ? f->ref : 1;
            if (f->flags & FR_ANON) { if (users == 1) m->anon++; else m->cow++; }
            else {
                if (v->file && users > 1) users--;      /* the cache's or the memfd's own reference */
                if (!cache) m->shm++;
                else if (users == 1) m->fpriv++;
                else m->fshared++;
            }
            m->pss_b += PAGE_SIZE / users;
        }
    }
    kspin_unlock(&mm->lock);
}
static int statm_text(struct mm *mm, uint64_t vsz, char *b, size_t cap)
{
    struct muse m = { 0 };
    uint64_t rss = 0, sh = 0;
    if (mm) {
        mm_use(mm, &m, 1);
        rss = mm->rss;
        sh = m.fpriv + m.fshared + m.shm + m.dev;
        if (sh > rss) sh = rss;
    }
    return ksnprintf(b, cap, "%llu %llu %llu 0 0 %llu 0\n", (unsigned long long)(vsz / PAGE_SIZE), (unsigned long long)rss,
                     (unsigned long long)sh, (unsigned long long)(rss - sh));
}
static int rollup_text(struct mm *mm, char *b, size_t cap)
{
    struct muse m = { 0 };
    uint64_t lo = 0, hi = 0;
    if (!mm) return 0;
    mm_use(mm, &m, 0);
    kspin_lock(&mm->lock);
    if (mm->vmas) lo = mm->vmas->start;
    for (struct vma *v = mm->vmas; v; v = v->next) hi = v->end;
    uint64_t sw = mm->swapped;
    kspin_unlock(&mm->lock);
#define KB(x) ((unsigned long long)(x) * 4)
    return ksnprintf(b, cap, "%08llx-%08llx ---p 00000000 00:00 0                          [rollup]\n"
                     "Rss:            %8llu kB\nPss:            %8llu kB\nShared_Clean:   %8llu kB\nShared_Dirty:   %8llu kB\n"
                     "Private_Clean:  %8llu kB\nPrivate_Dirty:  %8llu kB\nAnonymous:      %8llu kB\nSwap:           %8llu kB\n",
                     (unsigned long long)lo, (unsigned long long)hi, KB(m.anon + m.cow + m.fpriv + m.fshared + m.shm + m.dev),
                     (unsigned long long)(m.pss_b >> 10), KB(m.fshared), KB(m.cow + m.shm + m.dev), KB(m.fpriv), KB(m.anon),
                     KB(m.anon + m.cow), KB(sw));
#undef KB
}
static int tid_text(struct uthread *u, int whole, const char *what, char *b, size_t cap)
{
    struct uproc *up = u->up;
    struct proc *p = u->p;
    char comm[16];
    strlcpy(comm, whole ? proc_name(p) : tname_of(u), sizeof comm);
    if (!strcmp(what, "smaps_rollup")) return rollup_text(up->mm, b, cap);
    if (!strcmp(what, "comm")) return ksnprintf(b, cap, "%s\n", comm);
    uint64_t ut = 0, st = 0, vsz = 0, rss = 0, sw = 0;
    int nthr = 0;
    for (struct uthread *x = up->threads; x; x = x->next) {
        nthr++;
        if (whole || x == u) { ut += x->user_us; st += x->sys_us; }
    }
    if (up->mm) {
        kspin_lock(&up->mm->lock);
        for (struct vma *v = up->mm->vmas; v; v = v->next) vsz += v->end - v->start;
        kspin_unlock(&up->mm->lock);
        rss = up->mm->rss;
        sw = up->mm->swapped;
    }
    if (!strcmp(what, "statm")) return statm_text(up->mm, vsz, b, cap);
    /* field 3, the state: libdispatch counts the 'R' workers and starts more while too few run, so
     * a thread waiting anywhere (futex park, a wait queue, any system call but the reader's own) is
     * 'S'; one running in user mode, here or on an AP (blocked_on == &kwq), is 'R' */
    struct ux_insys *in = &ux_insys[(unsigned)u->tid & 511];
    int insys = in->tid == u->tid && in->nr >= 0 && u != ux_cur();
    char sc = u->dead || up->exiting ? 'Z'
            : u->parked || insys || (u->blocked_on && u->blocked_on != &u->kwq) ? 'S' : 'R';
    const char *sn = sc == 'R' ? "R (running)" : sc == 'S' ? "S (sleeping)" : "Z (zombie)";
    int pid = proc_pid(p), ppid = proc_ppid(p);
    if (!strcmp(what, "status"))
        return ksnprintf(b, cap, "Name:\t%s\nState:\t%s\nTgid:\t%d\nPid:\t%d\nPPid:\t%d\nUid:\t0\t0\t0\t0\n"
                         "Gid:\t0\t0\t0\t0\nVmSize:\t%8llu kB\nVmRSS:\t%8llu kB\nVmSwap:\t%8llu kB\nThreads:\t%d\n",
                         comm, sn, pid, u->tid, ppid, (unsigned long long)(vsz >> 10), (unsigned long long)(rss * 4),
                         (unsigned long long)(sw * 4), nthr);
    /* the 52 fields of proc(5); times in 100 Hz ticks */
    return ksnprintf(b, cap, "%d (%s) %c %d %d %d 0 -1 4194304 0 0 0 0 %llu %llu 0 0 20 0 %d 0 %llu %llu %llu "
                     "18446744073709551615 0 0 0 0 0 0 0 0 0 0 0 0 17 0 0 0 0 0 0 0 0 0 0 0 0 0 0\n",
                     u->tid, comm, sc, ppid, pid, pid, (unsigned long long)(ut / 10000), (unsigned long long)(st / 10000),
                     nthr, (unsigned long long)(u->start_us / 10000), (unsigned long long)vsz, (unsigned long long)rss);
}
#define FD_LIST_MAX PROC_FD_LIMIT
/* an open directory of ours: getdents64's records, made at the open; its path, for openat() from it */
struct pdir { size_t n, pos; uint32_t links; char path[64]; uint8_t t[]; };
static ssize_t pd_read(void *o, void *buf, size_t n, int ff) { (void)o; (void)buf; (void)n; (void)ff; return -EISDIR; }
static int64_t pd_seek(void *o, int64_t off, int whence)
{
    struct pdir *x = o;
    if (whence == SEEK_CUR && !off) return (int64_t)x->pos;
    if (whence != SEEK_SET || off < 0) return -EINVAL;
    size_t p = 0;                                       /* rewinddir, seekdir: a record's start (telldir's d_off) */
    while (p < x->n && p < (size_t)off) p += (size_t)(x->t[p + 16] | x->t[p + 17] << 8);
    return (int64_t)(x->pos = p);
}
static int pd_stat(void *o, struct vfs_stat *st) { st->mode = S_IFDIR | 0555; st->nlink = ((struct pdir *)o)->links; st->size = 0; return 0; }
/* "task" has a link per thread, as on Linux: Chromium's zygote counts its threads that way */
static uint32_t pdir_links(struct uthread *u, const char *what)
{
    uint32_t n = 2;
    if (!strcmp(what, "task")) for (struct uthread *x = u->up->threads; x; x = x->next) n += !x->dead;
    return n;
}
static const struct kobj_ops pdir_ops = {
    .name = "procdir", .read = pd_read, .poll = pt_poll, .stat = pd_stat, .seek = pd_seek, .release = pt_release,
};
static void pd_add(struct pdir *x, size_t cap, const char *name, int dir, uint64_t ino)
{
    size_t nl = strlen(name), rl = (19 + nl + 1 + 7) & ~(size_t)7;
    if (x->n + rl > cap) return;
    uint8_t *e = x->t + x->n;
    memset(e, 0, rl);
    x->n += rl;
    put64(e, ino);
    put64(e + 8, x->n);
    e[16] = (uint8_t)rl;
    e[17] = (uint8_t)(rl >> 8);
    e[18] = dir ? VFS_DT_DIR : VFS_DT_REG;
    memcpy(e + 19, name, nl);
}
static long pdir_open(const char *abs, struct uthread *u, int whole, const char *what, int flags, int cloexec)
{
    size_t cap = 512;
    int fds = !strcmp(what, "fd");
    if ((flags & O_ACCMODE) != O_RDONLY) return -EISDIR;
    int nfd = 0;
    if (fds) { while (nfd < FD_LIST_MAX) cap += proc_fd_kind(nfd++) ? 32 : 0; }
    else if (*what) for (struct uthread *x = u->up->threads; x; x = x->next) cap += 32;
    struct pdir *x = kmalloc(sizeof *x + cap);
    if (!x) return -ENOMEM;
    x->n = x->pos = 0;
    x->links = pdir_links(u, what);
    strlcpy(x->path, abs, sizeof x->path);
    pd_add(x, cap, ".", 1, 1);
    pd_add(x, cap, "..", 1, 1);
    if (fds) {
        for (int i = 0; i < nfd; i++) {
            char nm[16];
            if (!proc_fd_kind(i)) continue;
            ksnprintf(nm, sizeof nm, "%d", i);
            size_t at = x->n;
            pd_add(x, cap, nm, 0, 0x71000000ull + (uint64_t)i);
            if (x->n > at) x->t[at + 18] = VFS_DT_LNK;
        }
    } else if (*what) {
        for (struct uthread *y = u->up->threads; y; y = y->next) {
            char nm[16];
            ksnprintf(nm, sizeof nm, "%d", y->tid);
            if (!y->dead) pd_add(x, cap, nm, 1, 0x70000000ull + (uint64_t)y->tid * 8);
        }
    } else {
        for (int i = 0; i < 4 + whole; i++) pd_add(x, cap, pfiles[i], 0, 0x70000001ull + (uint64_t)u->tid * 8 + (uint64_t)i);
        if (whole) pd_add(x, cap, "task", 1, 0x70000006ull + (uint64_t)u->tid * 8);
        if (!strcmp(abs, "/proc/self")) pd_add(x, cap, "maps", 0, 0x70000007ull);
    }
    int fd = proc_fd_new_obj(&pdir_ops, x, O_RDONLY | (flags & O_NONBLOCK), cloexec);
    if (fd < 0) kmfree(x);
    return fd;
}
/* /proc itself: the nodes that lie there and a folder for each process, lowest number first, as Linux programs look for
 * processes ("/proc/[0-9]*").  Not behind the fence: such a program gets the nodes alone, as before. */
static long proot_open(int flags, int cloexec)
{
    if ((flags & O_ACCMODE) != O_RDONLY) return -EISDIR;
    int last = 0, err = 0;
    size_t cap = 1024;
    vfs_file *d = vfs_open("/proc", O_RDONLY | O_DIRECTORY, 0, &err);
    if (!d) return err;
    struct vfs_dirent *de = kmalloc(sizeof *de);
    if (!de) { vfs_close(d); return -ENOMEM; }
    while (vfs_readdir(d, de) > 0) cap += (19 + strlen(de->name) + 1 + 7) & ~(size_t)7;
    vfs_close(d);
    for (struct uproc *up = ux_all; up; up = up->next_all) cap += 32;
    struct pdir *x = kmalloc(sizeof *x + cap);
    if (!x) { kmfree(de); return -ENOMEM; }
    x->n = x->pos = 0;
    x->links = 2;
    strlcpy(x->path, "/proc", sizeof x->path);
    pd_add(x, cap, ".", 1, 1);
    pd_add(x, cap, "..", 1, 1);
    if ((d = vfs_open("/proc", O_RDONLY | O_DIRECTORY, 0, &err)) != 0) {
        while (vfs_readdir(d, de) > 0) {
            const char *q = de->name;
            if (!strcmp(q, ".") || !strcmp(q, "..") || num_at(&q) >= 0) continue;
            size_t at = x->n;
            pd_add(x, cap, de->name, 0, de->ino ? de->ino : 1);
            if (x->n > at) x->t[at + 18] = de->type;
        }
        vfs_close(d);
    }
    kmfree(de);
    for (;;) {                                          /* nothing waits from here on: the list stays as it is */
        int next = 0;
        char nm[16];
        for (struct uproc *up = ux_all; up; up = up->next_all) {
            int pid = up->p && up->main && !up->main->dead ? proc_pid(up->p) : 0;
            if (pid > last && (!next || pid < next)) next = pid;
        }
        if (!next) break;
        ksnprintf(nm, sizeof nm, "%d", next);
        pd_add(x, cap, nm, 1, 0x70000000ull + (uint64_t)next * 8);
        x->links++;
        last = next;
    }
    int fd = proc_fd_new_obj(&pdir_ops, x, O_RDONLY | (flags & O_NONBLOCK), cloexec);
    if (fd < 0) kmfree(x);
    return fd;
}
/* /dev as a large program behind the fence sees it: what it may open */
long ux_dev_dir(int flags, int cloexec)
{
    static const char *const name[] = { "null", "zero", "full", "random", "urandom", "video0", "video1", "video2", "video3" };
    struct vfs_stat st;
    char p[24];
    if ((flags & O_ACCMODE) != O_RDONLY) return -EISDIR;
    struct pdir *x = kmalloc(sizeof *x + 512);
    if (!x) return -ENOMEM;
    x->n = x->pos = 0;
    x->links = 2;
    strlcpy(x->path, "/dev", sizeof x->path);
    pd_add(x, 512, ".", 1, 1);
    pd_add(x, 512, "..", 1, 1);
    for (unsigned i = 0; i < sizeof name / sizeof *name; i++) {
        size_t at = x->n;
        ksnprintf(p, sizeof p, "/dev/%s", name[i]);
        if (vfs_stat(p, &st)) continue;
        pd_add(x, 512, name[i], 0, st.ino ? st.ino : 0x72000000ull + i);
        x->t[at + 18] = 2;                              /* DT_CHR */
    }
    int fd = proc_fd_new_obj(&pdir_ops, x, O_RDONLY | (flags & O_NONBLOCK), cloexec);
    if (fd < 0) kmfree(x);
    return fd;
}
/* open of /dev/fd, a list of the caller's own descriptors */
long ux_fd_dir(int flags, int cloexec) { return pdir_open("/dev/fd", ux_cur(), 1, "fd", flags, cloexec); }
/* getdents64 of such a directory; -ENOTDIR: not one */
long ux_proc_getdents(struct uthread *t, int fd, uint64_t ubuf, uint64_t n)
{
    struct pdir *x = proc_fd_obj(fd, &pdir_ops);
    if (!x) return -ENOTDIR;
    size_t p = x->pos;
    while (p < x->n) {
        size_t rl = (size_t)(x->t[p + 16] | x->t[p + 17] << 8);
        if (p + rl - x->pos > n) break;
        p += rl;
    }
    size_t c = p - x->pos;
    if (!c) return x->pos < x->n ? -EINVAL : 0;
    if (ucopy_out(t->up->mm, ubuf, x->t + x->pos, c, 1)) return -EFAULT;
    x->pos = p;
    return (long)c;
}
const char *ux_proc_dirpath(int fd)
{
    struct pdir *x = proc_fd_obj(fd, &pdir_ops);
    return x ? x->path : 0;
}

/* /proc/cpuinfo for programs: every CPU, with the fields Linux programs look for (the core's node has one) */
static void cpuid_at(uint32_t leaf, uint32_t sub, uint32_t r[4])
{
    __asm__ volatile ("cpuid" : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3]) : "a"(leaf), "c"(sub));
}
static int smt_width(void)                              /* threads of one core */
{
    uint32_t r[4], max, xmax;
    cpuid_at(0, 0, r); max = r[0];
    cpuid_at(0x80000000u, 0, r); xmax = r[0];
    int w = 1;
    if (max >= 0xB) { cpuid_at(0xB, 0, r); if ((r[2] >> 8 & 0xFF) == 1) w = (int)(r[1] & 0xFFFF); }
    else if (xmax >= 0x8000001Eu) { cpuid_at(0x8000001Eu, 0, r); w = (int)(r[1] >> 8 & 0xFF) + 1; }
    return w < 1 || smp_cpus() % w ? 1 : w;
}
/* the cache Linux calls indexI: its level, type (1 data, 2 instructions, 3 both) and size in KiB; 0 = no such */
static int cpu_cache(int i, int *level, int *type)
{
    uint32_t r[4];
    cpuid_at(0x80000000u, 0, r);
    uint32_t leaf = 4, xmax = r[0];
    cpuid_at(0, 0, r);
    if (r[1] == 0x68747541u) { if (xmax < 0x8000001Du) return 0; leaf = 0x8000001Du; }   /* "Auth"enticAMD */
    else if (r[0] < 4) return 0;
    cpuid_at(leaf, (uint32_t)i, r);
    *type = (int)(r[0] & 31);
    *level = (int)(r[0] >> 5 & 7);
    if (!*type) return 0;
    return (int)(((uint64_t)(r[1] >> 22) + 1) * ((r[1] >> 12 & 0x3FF) + 1) * ((r[1] & 0xFFF) + 1) * ((uint64_t)r[2] + 1) >> 10);
}
static size_t cpuinfo_text(char *b, size_t cap)
{
    uint32_t v[4], s[4], x[13] = { 0 };
    int lv, ty, l2 = cpu_cache(2, &lv, &ty), n = smp_cpus(), w = smt_width();
    cpuid_at(0, 0, v);
    cpuid_at(1, 0, s);
    char ven[13], *br = (char *)x;
    memcpy(ven, &v[1], 4); memcpy(ven + 4, &v[3], 4); memcpy(ven + 8, &v[2], 4);
    ven[12] = 0;
    for (uint32_t i = 0; i < 3; i++) cpuid_at(0x80000002u + i, 0, x + 4 * i);
    while (*br == ' ') br++;
    uint32_t fam = s[0] >> 8 & 15, mod = s[0] >> 4 & 15;
    if (fam == 6 || fam == 15) mod |= s[0] >> 12 & 0xF0;
    if (fam == 15) fam += s[0] >> 20 & 0xFF;
    uint64_t khz = clock_tsc_hz() / 1000;
    size_t o = 0;
    for (int c = 0; c < n && o + 400 < cap; c++)
        o += (size_t)ksnprintf(b + o, cap - o, "processor\t: %d\nvendor_id\t: %s\ncpu family\t: %u\nmodel\t\t: %u\nmodel name\t: %s\n"
                               "stepping\t: %u\ncpu MHz\t\t: %llu.%03u\ncache size\t: %d KB\nphysical id\t: 0\nsiblings\t: %d\n"
                               "core id\t\t: %d\ncpu cores\t: %d\n\n", c, ven, fam, mod, br, s[0] & 15, (unsigned long long)(khz / 1000),
                               (unsigned)(khz % 1000), l2, n, c / w, n / w);
    return o;
}
/* /sys/devices/system/cpu: what Firefox and others read there.  ctx: which file */
static ssize_t cpu_read(void *ctx, void *buf, size_t n, uint64_t off, int f)
{
    static const char *const ty[] = { "", "Data", "Instruction", "Unified" };
    int k = (int)(uintptr_t)ctx, l, lv = 0, t = 0;
    char b[32];
    (void)f;
    if (k == 0) l = ksnprintf(b, sizeof b, smp_cpus() > 1 ? "0-%d\n" : "%d\n", smp_cpus() - 1);
    else if (k == 14) l = ksnprintf(b, sizeof b, "%d\n", smp_cpus() - 1);         /* kernel_max: the largest number a CPU can have (PyTorch) */
    else if (k == 1) l = ksnprintf(b, sizeof b, "%llu\n", (unsigned long long)(clock_tsc_hz() / 1000));   /* kHz: the nominal speed, as acpi-cpufreq says without boost */
    else {
        int kb = cpu_cache((k - 2) / 3, &lv, &t);
        l = (k - 2) % 3 == 0 ? ksnprintf(b, sizeof b, "%dK\n", kb) : (k - 2) % 3 == 1 ? ksnprintf(b, sizeof b, "%d\n", lv)
                             : ksnprintf(b, sizeof b, "%s\n", ty[t & 3]);
    }
    if (off >= (uint64_t)l) return 0;
    if (n > (size_t)l - (size_t)off) n = (size_t)l - (size_t)off;
    memcpy(buf, b + off, n);
    return (ssize_t)n;
}
static const struct vfs_node_ops cpu_ops = { .read = cpu_read };
/* jellyfin: /sys/devices/system/node, one memory node with every CPU.  libnuma (x265, so Jellyfin's FFmpeg) counts the nodes there and
 * which CPUs each has; with none it made no CPU mask and x265 encoded without its threads.  ctx: 0 online/possible/has_*, 1 node0/cpumap,
 * 2 node0/cpulist, 3 node0/distance, 4 node0/meminfo */
static ssize_t node_read(void *ctx, void *buf, size_t n, uint64_t off, int f)
{
    char b[160];
    int k = (int)(uintptr_t)ctx, l, c = smp_cpus() > 64 ? 64 : smp_cpus();
    uint64_t m = c >= 64 ? ~0ull : (1ull << c) - 1, tot, fr, used;
    (void)f;
    if (k == 1) l = c > 32 ? ksnprintf(b, sizeof b, "%08x,%08x\n", (unsigned)(m >> 32), (unsigned)m) : ksnprintf(b, sizeof b, "%x\n", (unsigned)m);
    else if (k == 2) l = ksnprintf(b, sizeof b, c > 1 ? "0-%d\n" : "%d\n", c - 1);
    else if (k == 3) l = ksnprintf(b, sizeof b, "10\n");
    else if (k == 4) {
        pm_stats(&tot, &fr, &used);
        l = ksnprintf(b, sizeof b, "Node 0 MemTotal:       %8llu kB\nNode 0 MemFree:        %8llu kB\nNode 0 MemUsed:        %8llu kB\n",
                      (unsigned long long)(tot * 4), (unsigned long long)(fr * 4), (unsigned long long)((tot - fr) * 4));
    } else l = ksnprintf(b, sizeof b, "0\n");
    if (off >= (uint64_t)l) return 0;
    if (n > (size_t)l - (size_t)off) n = (size_t)l - (size_t)off;
    memcpy(buf, b + off, n);
    return (ssize_t)n;
}
static const struct vfs_node_ops node_ops = { .read = node_read };
/* at file level with a name of its own (a static local would renumber the others, name.N, and lose their data in a live update) */
static const struct { const char *path; uintptr_t k; } node_files[] = {
        { "/sys/devices/system/node/online", 0 }, { "/sys/devices/system/node/possible", 0 }, { "/sys/devices/system/node/has_cpu", 0 },
        { "/sys/devices/system/node/has_memory", 0 }, { "/sys/devices/system/node/has_normal_memory", 0 },
        { "/sys/devices/system/node/node0/cpumap", 1 }, { "/sys/devices/system/node/node0/cpulist", 2 },
        { "/sys/devices/system/node/node0/distance", 3 }, { "/sys/devices/system/node/node0/meminfo", 4 },
};
static void node_nodes(void)
{
    for (size_t i = 0; i < sizeof node_files / sizeof node_files[0]; i++)
        vfs_synth_node(node_files[i].path, S_IFREG | 0444, 0, &node_ops, (void *)node_files[i].k);
}
/* /proc/sys limits that programs read (Chromium's file watcher, GLib): ctx is the number */
static ssize_t limit_read(void *ctx, void *buf, size_t n, uint64_t off, int f)
{
    char b[24];
    int l = ksnprintf(b, sizeof b, "%llu\n", (unsigned long long)(uintptr_t)ctx);
    (void)f;
    if (off >= (uint64_t)l) return 0;
    if (n > (size_t)l - (size_t)off) n = (size_t)l - (size_t)off;
    memcpy(buf, b + off, n);
    return (ssize_t)n;
}
static const struct vfs_node_ops limit_ops = { .read = limit_read };
static void limit_nodes(void)
{
    static const struct { const char *path; uintptr_t v; } l[] = {
        { "/proc/sys/fs/inotify/max_user_watches", 65536 }, { "/proc/sys/fs/inotify/max_user_instances", 128 },
        { "/proc/sys/fs/inotify/max_queued_events", 16384 }, { "/proc/sys/fs/nr_open", PROC_FD_LIMIT },
        /* bwrap reads these first;  With them bwrap reaches its clone, gets EINVAL (no CLONE_NEW*, ux_clone) and says "Creating new
         * namespace failed", which glycin knows: it runs the decoders without bwrap */
        { "/proc/sys/kernel/overflowuid", 65534 }, { "/proc/sys/kernel/overflowgid", 65534 },
    };
    for (size_t i = 0; i < sizeof l / sizeof l[0]; i++) vfs_synth_node(l[i].path, S_IFREG | 0444, 0, &limit_ops, (void *)l[i].v);
}
/* the network switches that VPN programs set with sysctl (wg-quick and Windscribe's helper:
 * net.ipv4.conf.all.src_valid_mark=1; rp_filter).  DeviOS's routing has no reverse-path filter, so they change nothing: a write is kept and
 * read back.  ctx: the switch's number in net_sysctl_val; file-level variables with names of their own (a live update keeps them) */
static uint32_t net_sysctl_val[4] = { 0, 0, 0, 0 };
static const char *const net_sysctl_paths[4] = { "/proc/sys/net/ipv4/conf/all/src_valid_mark", "/proc/sys/net/ipv4/conf/default/src_valid_mark",
                                                 "/proc/sys/net/ipv4/conf/all/rp_filter", "/proc/sys/net/ipv4/conf/default/rp_filter" };
static ssize_t net_sysctl_read(void *ctx, void *buf, size_t n, uint64_t off, int f)
{
    char b[16];
    int l = ksnprintf(b, sizeof b, "%u\n", net_sysctl_val[(uintptr_t)ctx & 3]);
    (void)f;
    if (off >= (uint64_t)l) return 0;
    if (n > (size_t)l - (size_t)off) n = (size_t)l - (size_t)off;
    memcpy(buf, b + off, n);
    return (ssize_t)n;
}
static ssize_t net_sysctl_write(void *ctx, const void *buf, size_t n, uint64_t off, int f)
{
    char b[16];
    size_t k = n < sizeof b - 1 ? n : sizeof b - 1;
    (void)off; (void)f;
    memcpy(b, buf, k);
    b[k] = 0;
    if (b[0] < '0' || b[0] > '9') return -EINVAL;
    net_sysctl_val[(uintptr_t)ctx & 3] = (uint32_t)kstrtol(b, 0, 10);
    return (ssize_t)n;
}
static const struct vfs_node_ops net_sysctl_ops = { .read = net_sysctl_read, .write = net_sysctl_write };
static void net_sysctl_nodes(void)
{
    for (uintptr_t i = 0; i < 4; i++) vfs_synth_node(net_sysctl_paths[i], S_IFREG | 0644, 0, &net_sysctl_ops, (void *)i);
}
static void cpu_nodes(void)
{
    static const char *const top[] = { "possible", "present", "online", "kernel_max" }, *const cf[] = { "size", "level", "type" };
    char p[80];
    int lv, ty;
    for (int i = 0; i < 4; i++) {
        ksnprintf(p, sizeof p, "/sys/devices/system/cpu/%s", top[i]);
        vfs_synth_node(p, S_IFREG | 0444, 0, &cpu_ops, i < 3 ? 0 : (void *)14);
    }
    for (int c = 0; c < smp_cpus(); c++) {
        ksnprintf(p, sizeof p, "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", c);
        vfs_synth_node(p, S_IFREG | 0444, 0, &cpu_ops, (void *)1);
    }
    for (int i = 0; i < 4 && cpu_cache(i, &lv, &ty); i++)
        for (int k = 0; k < 3; k++) {
            ksnprintf(p, sizeof p, "/sys/devices/system/cpu/cpu0/cache/index%d/%s", i, cf[k]);
            vfs_synth_node(p, S_IFREG | 0444, 0, &cpu_ops, (void *)(uintptr_t)(2 + 3 * i + k));
        }
}

/* /proc/PID/exe (self, thread-self, task/TID too): the file that process runs, or 0: another path, or no
 * entry (see exe_set).  The caller copies it before anything that may sleep */
const char *ux_proc_exe(const char *abs)
{
    char d[64];
    struct uthread *u;
    int whole;
    const char *what;
    size_t l = strlen(abs);
    if (l < 5 || l - 4 >= sizeof d || strcmp(abs + l - 4, "/exe")) return 0;
    memcpy(d, abs, l - 4);
    d[l - 4] = 0;
    return proc_path(d, &u, &whole, &what) == 2 && !*what ? exe_of(u->up) : 0;
}

/* /proc/PID/oom_score_adj of a program that runs */
static int is_oom_adj(const char *abs)
{
    char d[64];
    struct uthread *u;
    int whole;
    const char *what;
    size_t l = strlen(abs);
    if (l < 15 || l - 14 >= sizeof d || strcmp(abs + l - 14, "/oom_score_adj")) return 0;
    memcpy(d, abs, l - 14);
    d[l - 14] = 0;
    return proc_path(d, &u, &whole, &what) == 2 && !*what;
}

/* open of such a path: an fd, or -ENOSYS (not ours: the VFS goes on) */
/* /proc/meminfo.  The core's (vm_mem_summary) looks at every page frame there is, 3 to 7 ms with the kernel's lock; the
 * language model's two programs asked 7 times a second each, and everybody else stood still meanwhile.  So the frames are
 * counted every 10 s, and in between what is free and what the file cache holds is brought up to date from the counters. */
static struct { struct vm_summary s; uint64_t ms, tot, fr, cache; } mi_last;
static int meminfo_text(char *b, size_t cap)
{
    uint64_t tot, fr, used, cache = vm_cache_pages(), now = clock_ms();
    pm_stats(&tot, &fr, &used);
    if (!mi_last.ms || now - mi_last.ms >= 10000) {
        vm_mem_summary(&mi_last.s);
        mi_last.ms = now;
        mi_last.tot = tot;
        mi_last.fr = fr;
        mi_last.cache = cache;
    }
    struct vm_summary s = mi_last.s;
    int64_t d = ((int64_t)(fr - mi_last.fr) - (int64_t)(tot - mi_last.tot)) * 4096, c = (int64_t)(cache - mi_last.cache) * 4096;
    int64_t f = (int64_t)s.free + d, a = (int64_t)s.avail + d + c, h = (int64_t)s.cache + c;
    s.free = f < 0 ? 0 : (uint64_t)f > s.total ? s.total : (uint64_t)f;
    s.avail = a < 0 ? 0 : (uint64_t)a > s.total ? s.total : (uint64_t)a;
    s.cache = h < 0 ? 0 : (uint64_t)h;
#define KB(x) (unsigned long long)((x) >> 10)
    int l = ksnprintf(b, cap,
        "MemTotal:       %8llu kB\nMemFree:        %8llu kB\nMemAvailable:   %8llu kB\nBuffers:               0 kB\n"
        "Cached:         %8llu kB\nSwapCached:            0 kB\nAnonPages:      %8llu kB\nMapped:         %8llu kB\n"
        "Shmem:          %8llu kB\nKernel:         %8llu kB\nPageTables:     %8llu kB\nSwapTotal:      %8llu kB\n"
        "SwapFree:       %8llu kB\nCommitLimit:    %8llu kB\n",
        KB(s.total), KB(s.free), KB(s.avail), KB(s.cache), KB(s.anon), KB(s.cache), KB(s.shm), KB(s.kernel),
        KB(s.ptables), KB(s.swap_total), KB(s.swap_free), KB(s.total / 2 + s.swap_total));
#undef KB
    return l;
}

long ux_proc_open(const char *abs, int flags, int cloexec)
{
    struct uthread *u;
    int whole;
    const char *what;
    if (!strcmp(abs, "/proc/self/status")) return -ENOSYS;  /* the synthetic node (status_text) */
    long pr = ptr_proc_open(abs, flags, cloexec);       /* /proc/PID/{mem,auxv,maps} (ux_ptrace.c) */
    if (pr != -ENOSYS) return pr;
    const char *exe = ux_proc_exe(abs);
    if (exe) {
        char *p = kstrdup(exe);
        int fd = p ? p_open(p, flags, 0) : -ENOMEM;
        kmfree(p);
        if (fd >= 0 && cloexec) proc_fd_cloexec(fd, 1);
        return fd;
    }
    if (is_oom_adj(abs)) {
        struct ptext *x = kmalloc(sizeof *x + 4);
        if (!x) return -ENOMEM;
        memcpy(x->t, "0\n", 2);
        x->n = 2;
        x->pos = 0;
        int fd = proc_fd_new_obj(&poom_ops, x, flags & (O_ACCMODE | O_NONBLOCK), cloexec);
        if (fd < 0) kmfree(x);
        return fd;
    }
    if (!strcmp(abs, "/proc/mounts") || !strcmp(abs, "/proc/self/mounts")) {     /* one that can be read again from its start (Java) */
        struct vfs_mountinfo *m = kmalloc(16 * sizeof *m);
        struct ptext *x = kmalloc(sizeof *x + 4096);
        int fd = -ENOMEM;
        if (m && x) {
            size_t o = 0;
            for (int i = 0, n = vfs_mounts(m, 16); i < n && o < 3800; i++)
                o += (size_t)ksnprintf(x->t + o, 4096 - o, "%s %s %s %s 0 0\n", m[i].source, m[i].target, m[i].fstype,
                                       m[i].flags & VFS_MNT_RDONLY ? "ro" : "rw");
            x->n = o;
            x->pos = 0;
            fd = proc_fd_new_obj(&ptext_ops, x, O_RDONLY | (flags & O_NONBLOCK), cloexec);
        }
        kmfree(m);
        if (fd < 0) kmfree(x);
        return fd;
    }
    if (!strcmp(abs, "/proc/cpuinfo") && (flags & O_ACCMODE) == O_RDONLY) {
        size_t cap = 512 * (size_t)smp_cpus() + 512;
        struct ptext *x = kmalloc(sizeof *x + cap);
        if (!x) return -ENOMEM;
        x->n = cpuinfo_text(x->t, cap);
        x->pos = 0;
        int fd = proc_fd_new_obj(&ptext_ops, x, O_RDONLY | (flags & O_NONBLOCK), cloexec);
        if (fd < 0) kmfree(x);
        return fd;
    }
    if (!strcmp(abs, "/proc/meminfo") && (flags & O_ACCMODE) == O_RDONLY) {
        struct ptext *x = kmalloc(sizeof *x + 1024);
        if (!x) return -ENOMEM;
        x->n = (size_t)meminfo_text(x->t, 1024);
        x->pos = 0;
        int fd = proc_fd_new_obj(&ptext_ops, x, O_RDONLY | (flags & O_NONBLOCK), cloexec);
        if (fd < 0) kmfree(x);
        return fd;
    }
    if (!strcmp(abs, "/proc") && ux_cur() && !FENCED(ux_cur())) return proot_open(flags, cloexec);
    int k = proc_path(abs, &u, &whole, &what);
    if (k == 0) return -ENOSYS;
    if (k == 2) return pdir_open(abs, u, whole, what, flags, cloexec);
    if ((flags & O_ACCMODE) != O_RDONLY) return -EACCES;
    if (flags & O_DIRECTORY) return -ENOTDIR;
    struct ptext *x = kmalloc(sizeof *x + 1024);
    if (!x) return -ENOMEM;
    int l = tid_text(u, whole, what, x->t, 1024);
    x->n = l < 0 ? 0 : (size_t)l > 1023 ? 1023 : (size_t)l;
    x->pos = 0;
    int fd = proc_fd_new_obj(&ptext_ops, x, O_RDONLY | (flags & O_NONBLOCK), cloexec);
    if (fd < 0) kmfree(x);
    return fd;
}
/* stat of such a path: 0, or -ENOSYS (not ours) */
long ux_proc_stat(const char *abs, struct vfs_stat *st)
{
    struct uthread *u;
    int whole;
    const char *what, *exe = ux_proc_exe(abs);
    if (exe) {                                          /* the link followed; -ENOENT: the file was deleted */
        char *p = kstrdup(exe);
        int r = p ? vfs_stat(p, st) : -ENOMEM;
        kmfree(p);
        return r;
    }
    int k = is_oom_adj(abs) ? 1 : proc_path(abs, &u, &whole, &what);
    if (!k) return -ENOSYS;
    memset(st, 0, sizeof *st);
    if (is_oom_adj(abs)) { st->mode = S_IFREG | 0644; st->nlink = 1; st->ino = 0x6FFFFFFEull; st->dev = 0x4; return 0; }
    st->mode = k == 2 ? S_IFDIR | 0555 : S_IFREG | 0444;
    st->nlink = k == 2 ? 2 : 1;
    if (k == 2 && *what) st->nlink = pdir_links(u, what);
    int i = 0;
    if (k == 2) i = *what ? 6 : 0;                      /* the same numbers as pdir_open's */
    else while (strcmp(what, pfiles[i++])) { }
    st->ino = 0x70000000ull + (uint64_t)u->tid * 8 + (uint64_t)i;
    st->dev = 0x4;
    return 0;
}

/* room for every mapping (Firefox has hundreds; glibc's
 * pthread_getattr_np needs the [stack] line, which comes last) */
static size_t maps_cap(void)
{
    struct proc *p = proc_cur();
    struct uproc *up = p ? proc_ux(p) : 0;
    size_t n = 0;
    if (!up || !up->mm) return 16384;
    kspin_lock(&up->mm->lock);
    for (struct vma *v = up->mm->vmas; v; v = v->next) n++;
    kspin_unlock(&up->mm->lock);
    n = n * 100 + 1024;
    return n < 16384 ? 16384 : n;
}

int kloop_top_text(char *b, size_t cap);
int kloop_busy_text(char *b, size_t cap);
extern uint64_t wm_idle_us;                 /* desktop.c: CPU 0's halted time */
extern uint64_t ahci_cmds, ahci_wait_us, ahci_spin_us, ahci_sleep_us;    /* ahci.c */
int task_bkl_text(char *b, size_t cap);     /* task.c */
static int fence_perf_text(char *b, size_t cap);   /* ux_fence.c (discord-perf) */
static int pth_text(char *b, size_t cap);           /* linux_fs.c (p1-exec-vfs) */
int task_io_text(char *b, size_t cap);      /* task.c */
static ssize_t self_read(void *ctx, void *buf, size_t n, uint64_t off, int f)
{
    (void)f;
    size_t cap = (int)(uintptr_t)ctx == 0 ? maps_cap() : 16384;
    char *b = kmalloc(cap);
    if (!b) return -ENOMEM;
    int l = (int)(uintptr_t)ctx == 0 ? maps_text(b, cap) : (int)(uintptr_t)ctx == 1 ? status_text(b, cap) :
            (int)(uintptr_t)ctx == 3 ? (int)insys_text(b, cap) : 0;
    if ((int)(uintptr_t)ctx == 2) {                     /* /proc/cpustat: program time per CPU, ms */
        uint64_t u, sy, id;
        l = ksnprintf(b, 16384, "cpu  user_ms  sys_ms  idle_ms  (programs; idle: APs only)\n");
        for (int c = 0; sched_cpu_stats(c, &u, &sy, &id) == 0 && l < 16000; c++)
            l += ksnprintf(b + l, 16384 - (size_t)l, "%3d %8llu %7llu %8llu\n", c, (unsigned long long)(u / 1000),
                           (unsigned long long)(sy / 1000), (unsigned long long)(id / 1000));
        l += ksnprintf(b + l, 16384 - (size_t)l, "cpu0 halted_ms %llu uptime_ms %llu; ahci %llu commands, %llu ms waiting, "
                       "%llu ms spun, %llu ms slept\n",   /* spun = CPUs busy on the disk, slept = free */
                       (unsigned long long)(wm_idle_us / 1000), (unsigned long long)clock_ms(),   /* for deltas */
                       (unsigned long long)ahci_cmds, (unsigned long long)(ahci_wait_us / 1000),
                       (unsigned long long)(ahci_spin_us / 1000), (unsigned long long)(ahci_sleep_us / 1000));
        uint64_t n, mx, a, z;
        sched_loop_stats(&n, &mx, &a, &z);
        l += ksnprintf(b + l, 16384 - (size_t)l, "main loop since the last read: %llu passes, longest gap %llu ms, "
                       "gaps over 33 ms: %llu, over 100 ms: %llu\n", (unsigned long long)n, (unsigned long long)(mx / 1000),
                       (unsigned long long)a, (unsigned long long)z);
        l += ksnprintf(b + l, 16384 - (size_t)l, "main loop kept awake by:");
        l += kloop_busy_text(b + l, 16384 - (size_t)l - 2);
        l += ksnprintf(b + l, 16384 - (size_t)l, "\n");
        l += ksnprintf(b + l, 16384 - (size_t)l, "main loop's time since the last read, ms: ");      /* it holds the kernel's lock meanwhile */
        l += kloop_top_text(b + l, 1024);
        l += ksnprintf(b + l, 16384 - (size_t)l, "\n");
        l += sc_text(b + l, 16384 - (size_t)l);
        l += task_bkl_text(b + l, 16384 - (size_t)l);
        l += task_io_text(b + l, 16384 - (size_t)l);
        l += fc_text(b + l, 16384 - (size_t)l);
        l += exp_text(b + l, 16384 - (size_t)l);  /* p1-exec-vfs */
        l += pth_text(b + l, 16384 - (size_t)l);
        l += big_text(b + l, 16384 - (size_t)l);
        l += ksnprintf(b + l, 16384 - (size_t)l, "asked again with nothing new: %llu\n", (unsigned long long)ask_again);
        l += fence_perf_text(b + l, 16384 - (size_t)l);      /* discord-perf */
        l += ksnprintf(b + l, 16384 - (size_t)l, "without the lock%s: sent %llu received %llu empty %llu eventfd %llu polls %llu parked %llu woken %llu, not %llu\n",
                       ln_on ? "" : " (off)", (unsigned long long)ln_did[0], (unsigned long long)ln_did[1], (unsigned long long)ln_did[2],
                       (unsigned long long)ln_did[3], (unsigned long long)ln_did[4], (unsigned long long)ln_did[5],
                       (unsigned long long)ln_did[6], (unsigned long long)ln_did[7]);
        l += ln_poll_text(b + l, 16384 - (size_t)l);     /* smp-linux */
        l += procs_text(b + l, 16384 - (size_t)l);
        l += ux_wstat_text(b + l, 16384 - (size_t)l);
        if (wl_stats_text) {
            extern uint64_t kpoll_targeted, kpoll_all, kpw_early, kpw_hit, kpw_other;
            l += ksnprintf(b + l, 16384 - (size_t)l, "kpoll kicks: %llu targeted, %llu to all; masked waits: %llu early, %llu kicked, %llu other\n",
                           (unsigned long long)kpoll_targeted, (unsigned long long)kpoll_all, (unsigned long long)kpw_early,
                           (unsigned long long)kpw_hit, (unsigned long long)kpw_other);
            l += ksnprintf(b + l, 16384 - (size_t)l, "wl:");
            l += wl_stats_text(b + l, 16384 - l - 2);
            l += ksnprintf(b + l, 16384 - (size_t)l, "\n");
        }
    }
    if ((size_t)l > cap - 1) l = (int)(cap - 1);
    ssize_t r = 0;
    if (off < (uint64_t)l) {
        r = (ssize_t)((size_t)l - (size_t)off < n ? (size_t)l - (size_t)off : n);
        memcpy(buf, b + off, (size_t)r);
    }
    kmfree(b);
    return r;
}
static const struct vfs_node_ops self_ops = { .read = self_read };

/* when CPU 0 stays over 80% busy for 30 s, log what it did, every
 * 30 s (the log shows it): "cpu0: busy ..." lines */
int kloop_top_text(char *b, size_t cap);
int kloop_busy_text(char *b, size_t cap);
static int cpu0_watch(void *arg)
{
    (void)arg;
    static uint64_t last_ms, last_idle, last_log_ms, ap_last[SMP_MAX_CPUS];
    static int busy_s;
    uint64_t now = clock_ms();
    if (now - last_ms < 1000) return 0;
    uint64_t el = (now - last_ms) * 1000, idle = wm_idle_us - last_idle;
    int first = !last_ms;
    {                                           /* the disk's cost every 300 s, busy or not */
        static uint64_t d_ms, d_cmds, d_wait, d_spin, d_sl, d_idle;
        if (!d_ms) { d_ms = now; d_idle = wm_idle_us; }
        else if (now - d_ms >= 300000) {
            if (ahci_cmds != d_cmds)
                klog(KLOG_INFO, "disk: last %llu s: %llu commands, %llu ms waiting: CPUs spun %llu ms, tasks slept %llu ms; "
                     "CPU 0 halted %llu%%", (unsigned long long)((now - d_ms) / 1000), (unsigned long long)(ahci_cmds - d_cmds),
                     (unsigned long long)((ahci_wait_us - d_wait) / 1000), (unsigned long long)((ahci_spin_us - d_spin) / 1000),
                     (unsigned long long)((ahci_sleep_us - d_sl) / 1000),
                     (unsigned long long)((wm_idle_us - d_idle) / 10 / (now - d_ms)));
            d_ms = now; d_cmds = ahci_cmds; d_wait = ahci_wait_us; d_spin = ahci_spin_us; d_sl = ahci_sleep_us;
            d_idle = wm_idle_us;
        }
    }
    last_ms = now;
    last_idle = wm_idle_us;
    if (first) return 0;
    int pct = idle >= el ? 0 : (int)((el - idle) * 100 / el);
    busy_s = pct > 80 ? busy_s + 1 : 0;
    if (busy_s < 30 || now - last_log_ms < 30000) return 0;
    uint64_t span = last_log_ms && now - last_log_ms < 60000 ? now - last_log_ms : 30000;
    last_log_ms = now;
    char *b = kmalloc(2048);
    if (!b) return 0;
    static uint64_t a_cmds, a_us, a_spin, a_sl;    /* the disk's share; spun (a CPU busy) and slept (free) */
    int l = ksnprintf(b, 2048, "cpu0: busy %d%% for %d s; disk %llu commands %llu ms (spun %llu, slept %llu); APs busy %%:",
                      pct, busy_s, (unsigned long long)(ahci_cmds - a_cmds), (unsigned long long)((ahci_wait_us - a_us) / 1000),
                      (unsigned long long)((ahci_spin_us - a_spin) / 1000), (unsigned long long)((ahci_sleep_us - a_sl) / 1000));
    a_cmds = ahci_cmds;
    a_us = ahci_wait_us;
    a_spin = ahci_spin_us;
    a_sl = ahci_sleep_us;
    for (int c = 1; c < smp_cpus() && c < SMP_MAX_CPUS; c++) {
        uint64_t u, sy, id;
        if (sched_cpu_stats(c, &u, &sy, &id)) break;
        uint64_t v = u + sy, d = v - ap_last[c];
        ap_last[c] = v;
        l += ksnprintf(b + l, 2048 - (size_t)l, " %llu", (unsigned long long)(d / 10 / span));
    }
    {                                           /* are the APs taking programs, and how often they entered */
        static uint32_t ent_last[SMP_MAX_CPUS];
        l += ksnprintf(b + l, 2048 - (size_t)l, "; %d APs take programs, entries:", sched_ap_count());
        for (int c = 1; c < smp_cpus() && c < SMP_MAX_CPUS; c++) {
            uint32_t e = percpu[c].entries;
            l += ksnprintf(b + l, 2048 - (size_t)l, " %u", e - ent_last[c]);
            ent_last[c] = e;
        }
    }
    klog(KLOG_INFO, "%s", b);
    kloop_top_text(b, 2048);
    klog(KLOG_INFO, "cpu0: %s (ms in ~%llu s)", b, (unsigned long long)(span / 1000));
    l = ksnprintf(b, 2048, "cpu0: main loop kept awake by:");
    kloop_busy_text(b + l, 2048 - (size_t)l);
    klog(KLOG_INFO, "%s", b);
    sc_text(b, 2048);
    l = (int)strlen(b);
    if (l && b[l - 1] == '\n') b[l - 1] = 0;
    klog(KLOG_INFO, "cpu0: %s", b);
    if (wl_stats_text) {                        /* what the Wayland clients and the compositor exchange */
        l = ksnprintf(b, 2048, "cpu0: wl messages in ~%llu s:", (unsigned long long)(span / 1000));
        wl_stats_text(b + l, 2048 - l);
        klog(KLOG_INFO, "%s", b);
    }
    {                                           /* each program's threads, one log line each */
        char *pb = kmalloc(4096);
        if (pb) {
            procs_text(pb, 4096);
            for (char *ln = pb; *ln; ) {
                char *e = strchr(ln, '\n');
                if (e) *e = 0;
                if (*ln) klog(KLOG_INFO, "cpu0: %s", ln);
                if (!e) break;
                ln = e + 1;
            }
            kmfree(pb);
        }
    }
    kmfree(b);
    return 0;
}

/* vm.c's "read the page in" for every kind of file page: the page cache's, the big files', and since mmap-grow the shared mappings'
 * past the pages read so far (sm_fill) */
static int vfile_fill(struct vfile *v, uint64_t idx)
{
    if (v->ops == &sm_vops) return sm_fill((struct smap *)v, idx);
    return fc_fill(v, idx);
}

/* one poller for both: a module has room for 4 (module.c's MOD_MAX_POLL), and ux_sock.c's net_watch, the fifth, got none */
static int files_poll(void *arg) { return fc_reap(arg) | sm_poll(arg) | big_reap(); }

void ux_init(void)
{
    kloop_add("cpu0watch", cpu0_watch, 0);
    kloop_add("futex-park", pk_timeouts, 0);
    kloop_add("files", files_poll, 0);
    big_init();
    vm_vfile_fill = vfile_fill;                 /* mmap-grow: shared mappings' pages too */
    vm_vfile_trim = fc_trim;
    vm_vfile_clean = &fc_vops;
    vfs_synth_node("/proc/self/maps", S_IFREG | 0444, 0, &self_ops, (void *)0);
    vfs_synth_node("/proc/self/status", S_IFREG | 0444, 0, &self_ops, (void *)1);
    cpu_nodes();
    node_nodes();
    limit_nodes();
    net_sysctl_nodes();                                  /* the VPN programs' sysctl switches */
    vfs_synth_node("/proc/cpustat", S_IFREG | 0444, 0, &self_ops, (void *)2);
    vfs_synth_node("/proc/dvsys", S_IFREG | 0444, 0, &self_ops, (void *)3);
    vfs_synth_node("/proc/calltrace", S_IFREG | 0600, 0, &trc_ops, 0);
    vfs_synth_node("/proc/execmap", S_IFREG | 0600, 0, &exm_ops, 0);     /* p1-exec-vfs */
    ln_init();
    ux_fs_init();
}
