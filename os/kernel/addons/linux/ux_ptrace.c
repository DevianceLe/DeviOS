/* ux_ptrace.c -- ptrace(2) and what a debugger reads beside it: /proc/PID/mem, /proc/PID/auxv, /proc/PID/maps,
 * process_vm_readv/writev (part of linux.ko: linux_mod.c includes it right after linux.c).  Owner "I want
 * debugging support for the os.  gdb, ptrace etc": Alpine's gdb and strace run on it.
 *
 * Who is traced: a table of threads (ptr_tab), each with its tracer (a process).  Nobody traced: ptr_n is 0, and every hook
 * below costs one look at it.  A traced thread's system calls all come to CPU 0's way (ux_fast_call looks at ptr_cnt), so
 * that its calls, faults and signals pass the hooks.
 *
 * Stops.  A traced thread stops in its own K task:
 *   - a signal-delivery stop in ux_check (every signal but SIGKILL, ignored ones too, as on Linux), faults included: ux_fault
 *     queues them as thread signals (ptr_fault) and ux_check stops for them;
 *   - syscall-enter and -exit stops (PTRACE_SYSCALL) in ux_syscall; event stops (exec, clone, fork, vfork) where they happen.
 * The tracer is told by SIGCHLD and a wake-up of its wait4 (ptr_wait).  A signal stop waits in ux_check; a wake-up that
 * leaves it stopped (a signal for it, or a swap of linux.ko asking everyone out: uxc_quiesce wakes t->blocked_on) makes it
 * leave linux.ko with rip set to PTR_PARK, an address no program has: run_user gives vector 13 at once without entering
 * user mode, ux_trap sees PTR_PARK and returns, and the next ux_check (in the new linux.ko after a swap) waits again.
 * The table is file-level static data, adopted by the next version.  Syscall and event stops wait where they are (short:
 * a tracer looks and goes on); a swap of linux.ko meanwhile is refused after 3 s and comes later.
 *
 * The tracee's registers while it is stopped are its uthread's (rip is ptr_e.rip while parked).  Memory: ucopy into its
 * mm; a write to a page it may not write (a breakpoint in its code) makes the page its own copy first (ptr_poke).
 * Not here: hardware debug registers (watchpoints: gdb uses software ones, /etc/gdb/gdbinit says so), NT_X86_XSTATE
 * (gdb then reads the SSE state with GETFPREGS), PTRACE_GET_SYSCALL_INFO, seccomp events, group-stops (DeviOS has no job control for Linux programs). */

#define PTRACE_TRACEME      0
#define PTRACE_PEEKTEXT     1
#define PTRACE_PEEKDATA     2
#define PTRACE_PEEKUSER     3
#define PTRACE_POKETEXT     4
#define PTRACE_POKEDATA     5
#define PTRACE_POKEUSER     6
#define PTRACE_CONT         7
#define PTRACE_KILL         8
#define PTRACE_SINGLESTEP   9
#define PTRACE_GETREGS      12
#define PTRACE_SETREGS      13
#define PTRACE_GETFPREGS    14
#define PTRACE_SETFPREGS    15
#define PTRACE_ATTACH       16
#define PTRACE_DETACH       17
#define PTRACE_SYSCALL      24
#define PTRACE_ARCH_PRCTL   30
#define PTRACE_SETOPTIONS   0x4200
#define PTRACE_GETEVENTMSG  0x4201
#define PTRACE_GETSIGINFO   0x4202
#define PTRACE_SETSIGINFO   0x4203
#define PTRACE_GETREGSET    0x4204
#define PTRACE_SETREGSET    0x4205
#define PTRACE_SEIZE        0x4206
#define PTRACE_INTERRUPT    0x4207
#define PTRACE_LISTEN       0x4208
#define PTRACE_GETSIGMASK   0x420a
#define PTRACE_SETSIGMASK   0x420b

#define PTRACE_O_TRACESYSGOOD   0x01
#define PTRACE_O_TRACEFORK      0x02
#define PTRACE_O_TRACEVFORK     0x04
#define PTRACE_O_TRACECLONE     0x08
#define PTRACE_O_TRACEEXEC      0x10
#define PTRACE_O_EXITKILL       0x100000
#define PTRACE_O_MASK           (0xFF | 0x100000 | 0x200000)

#define PTRACE_EVENT_FORK   1
#define PTRACE_EVENT_VFORK  2
#define PTRACE_EVENT_CLONE  3
#define PTRACE_EVENT_EXEC   4
#define PTRACE_EVENT_STOP   128

#define PTR_NT_PRSTATUS     1
#define PTR_NT_PRFPREG      2
#define PTR_CLONE_UNTRACED  0x00800000ull
#define PTR_SIGTTIN         21
#define PTR_SIGTTOU         22
#define PTR_TF              0x100ull
#define PTR_USER_REGS       27                          /* struct user_regs_struct: 27 words */
#define PTR_DEBUGREG_AT     848                         /* offsetof(struct user, u_debugreg) */
#define PTR_USER_SIZE       912                         /* sizeof(struct user) */
#define PTR_PARK            PTR_PARK_AT              /* >= USER_TOP: run_user does not enter user mode with it (linux.c) */

enum { PS_FREE, PS_RUN, PS_STOP, PS_GONE, PS_DETACH };
enum { PM_CONT, PM_SYSCALL, PM_STEP };

struct ptr_e {
    int tid, pid, tracer;                   /* the thread, its process, the tracer's process */
    int state;                              /* PS_* */
    uint32_t opts;                          /* PTRACE_O_* */
    int seized, initial;                    /* SEIZE; the first stop of an auto-attached child is still to come */
    int mode;                               /* PM_*: how it was let go last */
    int status, reported;                   /* the wait status of the stop or the end; told to the tracer */
    int sig;                                /* the signal of a signal-delivery stop */
    int resume_sig;                         /* the tracer's signal when it let it go */
    int insys;                              /* 1 syscall-enter stop, 2 syscall-exit stop */
    long orig_rax;                          /* the call's number in a syscall stop */
    int parked;                             /* rip is PTR_PARK, the real one is in ptr_prip */
    int tf;                                 /* TF was set here for PTRACE_SINGLESTEP */
    int interrupt;                          /* PTRACE_INTERRUPT asked */
    int skip_enter;                         /* the call already had its enter stop */
    uint64_t eventmsg;
    int fault_sig, fault_code;              /* a fault queued as a thread signal (ptr_fault) */
    uint64_t fault_addr;
    int dsig, dcode, dfault;                /* the signal the tracer let through: delivered once, without a new stop */
    uint64_t daddr;
    uint8_t si[128];                        /* the stop's siginfo (GETSIGINFO) */
    struct waitq wq;                        /* the stopped thread waits here */
};
/* ptr_e's size stays as it is: a linux.ko whose ptr_tab has another size is not taken live (its data is adopted by name
 * and size), it waits for a restart.  A new field goes into an array of its own, by the entry's index (ptr_inr). */
#define PTR_MAX 256
static struct ptr_e ptr_tab[PTR_MAX];
static long ptr_inr[PTR_MAX];                           /* a call a stop cut short (-EINTR): it restarts unless a handler runs */
#define INR(e) ptr_inr[(e) - ptr_tab]
/* ptr_n (entries in use) is declared in linux.c */
static volatile uint16_t ptr_cnt[1024];                 /* traced tids by tid & 1023: APs look without the lock */
static struct waitq ptr_wq;                             /* tracers wait in wait4 here */
static uint64_t ptr_said;                               /* the log's line for an attach, at most every 10 s */
/* the real rip of a parked thread, by tid & 1023: a table of its own, so that a next linux.ko whose ptr_e is not the same
 * size (not adopted) still finds it */
static struct { int tid; uint64_t rip; } ptr_prip[1024];
static uint64_t ptr_rip(int tid) { return ptr_prip[(unsigned)tid & 1023].tid == tid ? ptr_prip[(unsigned)tid & 1023].rip : 0; }
static void ptr_rip_put(int tid, uint64_t rip) { ptr_prip[(unsigned)tid & 1023].tid = tid; ptr_prip[(unsigned)tid & 1023].rip = rip; }
static void ptr_unpark(struct uthread *t)
{
    if (t->regs.rip == PTR_PARK) t->regs.rip = ptr_rip(t->tid);
    if (ptr_prip[(unsigned)t->tid & 1023].tid == t->tid) ptr_prip[(unsigned)t->tid & 1023].tid = 0;
}

static struct ptr_e *ptr_find(int tid)
{
    if (!ptr_n || !ptr_cnt[(unsigned)tid & 1023]) return 0;
    for (int i = 0; i < PTR_MAX; i++)
        if (ptr_tab[i].state != PS_FREE && ptr_tab[i].tid == tid) return &ptr_tab[i];
    return 0;
}
static int ptr_traced(struct uthread *t) { return ptr_n && ptr_cnt[(unsigned)t->tid & 1023]; }   /* maybe: ux_fast_call */

static struct ptr_e *ptr_new(int tid, int pid, int tracer)
{
    for (int i = 0; i < PTR_MAX; i++)
        if (ptr_tab[i].state == PS_FREE) {
            struct ptr_e *e = &ptr_tab[i];
            memset(e, 0, sizeof *e);
            e->tid = tid;
            e->pid = pid;
            e->tracer = tracer;
            e->state = PS_RUN;
            e->orig_rax = -1;
            INR(e) = -1;
            ptr_cnt[(unsigned)tid & 1023]++;
            ptr_n++;
            return e;
        }
    return 0;
}
static void ptr_free(struct ptr_e *e)
{
    if (e->state == PS_FREE) return;
    if (ptr_cnt[(unsigned)e->tid & 1023]) ptr_cnt[(unsigned)e->tid & 1023]--;
    e->state = PS_FREE;
    e->tid = 0;
    waitq_wake_all(&e->wq);
    waitq_wake_all(&ptr_wq);                            /* a tracer in wait4 looks at its children again */
    if (ptr_n) ptr_n--;
}

static int ptr_alive(int pid)
{
    struct uthread *u = tid_find(pid);
    return u && u->up && !u->up->exiting;
}
static int ptr_killed(struct uthread *t)
{
    return t->up->exiting || t->dead || (t->sigpend & SIGB(SIGKILL)) || (*proc_sigpend_ptr(t->p) & (1u << SIGKILL));
}

/* a signal for one thread, of any process (tgkill/tkill, PTRACE_ATTACH's SIGSTOP); sig 0 only asks whether it is there */
static void ptr_kick(struct uthread *u)
{
    if (u->blocked_on && u->blocked_on != &u->kwq) waitq_wake_all(u->blocked_on);
    if (u->where != T_CPU0) sched_kick(u);
}
static void ptr_thread_kill(struct uthread *u, int sig)
{
    if (!sig) return;
    u->sigpend |= SIGB(sig);
    ptr_kick(u);
}

/* A tracer thread that went into wait4 before it was one (its child called PTRACE_TRACEME after the parent began to
 * wait: gdb's and strace's first checks do just that) sleeps in the core's proc_wait, which knows nothing of ptrace stops
 * and only comes back for a signal the program catches or a thread that is to end (ux_should_stop: t->dead).  So for a
 * moment it is marked to end: the core's wait returns -EINTR, sys_wait4/sys_waitid take the mark off at once (ptr_undead,
 * before anything else runs on it), and the call restarts, now through ptr_wait.  A thread already dead or ending is
 * never marked, and one whose process began to end meanwhile keeps the mark. */
static int ptr_pw[1024];                                /* tid & 1023: a thread in ptr_wait (ptr_wq wakes it) */
static int ptr_ud[1024];                                /* tid & 1023: a thread marked here */
static void ptr_wake_tracer(int tracer)
{
    struct uthread *m = tid_find(tracer);
    if (!m || !m->up || m->up->exiting) return;
    for (struct uthread *u = m->up->threads; u; u = u->next) {
        struct ux_insys *in = &ux_insys[(unsigned)u->tid & 511];
        if (u->dead || !u->blocked_on || u->blocked_on == &u->kwq || in->tid != u->tid || (in->nr != 61 && in->nr != 247))
            continue;
        if (ptr_pw[(unsigned)u->tid & 1023] == u->tid) continue;
        ptr_ud[(unsigned)u->tid & 1023] = u->tid;
        u->dead = 1;
        waitq_wake_all(u->blocked_on);
    }
}
static void ptr_undead(struct uthread *t)               /* sys_wait4 and sys_waitid, right after proc_wait */
{
    if (ptr_ud[(unsigned)t->tid & 1023] != t->tid) return;
    ptr_ud[(unsigned)t->tid & 1023] = 0;
    if (!t->up->exiting) t->dead = 0;
}

/* the tracer hears of it: its wait4 wakes, and SIGCHLD as for a child */
static void ptr_notify(struct ptr_e *e)
{
    waitq_wake_all(&ptr_wq);
    ptr_wake_tracer(e->tracer);
    proc_kill(e->tracer, SIGCHLD);
}

/* ------------------------------------------------------------------ the tracee's side */
static void ptr_si(struct ptr_e *e, int sig, int code, uint64_t a, int fault)
{
    memset(e->si, 0, sizeof e->si);
    put32(e->si, (uint32_t)sig);
    put32(e->si + 8, (uint32_t)code);
    if (fault) put64(e->si + 16, a);
    else put32(e->si + 16, (uint32_t)a);                /* si_pid */
}

/* wait while stopped: 1 let go (or killed, or the tracer gone), 0 woken while still stopped */
static int ptr_park(struct uthread *t, struct ptr_e *e)
{
    for (;;) {
        if (ptr_killed(t) || e->state != PS_STOP || e->tid != t->tid) return 1;
        if (!ptr_alive(e->tracer)) {                    /* its tracer ended without a word: as a detach */
            if (e->opts & PTRACE_O_EXITKILL) proc_kill(e->pid, SIGKILL);
            e->resume_sig = 0;
            e->mode = PM_CONT;
            e->state = PS_DETACH;
            return 1;
        }
        t->blocked_on = &e->wq;
        int r = waitq_wait_ms(&e->wq, 1000);
        t->blocked_on = 0;
        if (r != -ETIMEDOUT && e->state == PS_STOP && e->tid == t->tid && !ptr_killed(t)) return 0;
    }
}

static void ptr_restart(struct uthread *t, struct ptr_e *e);
/* let go: rip back, TF for a single step, the tracer's signal queued to be delivered once (ux_check) */
static void ptr_resumed(struct uthread *t, struct ptr_e *e)
{
    if (e->parked) { ptr_unpark(t); e->parked = 0; }
    if (ptr_killed(t)) return;
    int rs = e->resume_sig;
    e->resume_sig = 0;
    if (rs > 0 && rs <= 64 && rs != SIGKILL) {
        if (rs != e->sig) { e->dcode = 0; e->daddr = (uint64_t)e->tracer; e->dfault = 0; }   /* SI_USER from the tracer */
        e->dsig = rs;
        t->sigpend |= SIGB(rs);
    }
    if (e->state == PS_DETACH) {
        if (e->tf) t->regs.rflags &= ~PTR_TF;
        if (!(rs > 0 && rs <= 64 && t->up->sa[rs].handler > 1)) ptr_restart(t, e);    /* gdb -p, detach: a sleep goes on */
        ptr_free(e);
        return;
    }
    if (e->mode == PM_STEP) { t->regs.rflags |= PTR_TF; e->tf = 1; }
    else if (e->tf) { t->regs.rflags &= ~PTR_TF; e->tf = 0; }
}

/* stop with this wait status.  may_park: a signal stop may leave linux.ko (returns -1: ux_check returns at once) */
static int ptr_stop(struct uthread *t, struct ptr_e *e, int status, int may_park)
{
    if (e->tf) { t->regs.rflags &= ~PTR_TF; e->tf = 0; }
    fpu_save_here(t);
    e->status = status;
    e->reported = 0;
    e->state = PS_STOP;
    ptr_notify(e);
    for (;;) {
        if (ptr_park(t, e)) break;
        if (may_park) {
            ptr_rip_put(t->tid, t->regs.rip);
            e->parked = 1;
            t->regs.rip = PTR_PARK;
            return -1;
        }
        task_sleep_ms(2);                               /* waits where it is (a syscall or event stop) */
    }
    if (e->state == PS_STOP && !ptr_killed(t)) e->state = PS_RUN;   /* the tracer went away (EXITKILL kills it) */
    ptr_resumed(t, e);
    return 0;
}

/* ux_check, first: a thread that is stopped (parked) waits again; one the tracer let go meanwhile goes on.
 * 1: ux_check returns now (still stopped) */
static int ptr_check_top(struct uthread *t)
{
    struct ptr_e *e = ptr_find(t->tid);
    if (!e) {
        if (t->regs.rip == PTR_PARK) {                  /* its entry went (a linux.ko that did not take the table): it goes on */
            ptr_unpark(t);
            if (t->regs.rip == 0 || t->regs.rip == PTR_PARK) ux_fatal(t, SIGKILL);
        }
        return 0;
    }
    if (!e->parked) {
        if (e->state == PS_DETACH) ptr_resumed(t, e);
        return 0;
    }
    if (e->state == PS_STOP && !ptr_park(t, e)) return 1;
    if (e->state == PS_STOP && !ptr_killed(t)) e->state = PS_RUN;
    ptr_resumed(t, e);
    return 0;
}

/* A traced thread stops for every signal, ignored ones too, so its blocking calls end with -EINTR where an untraced one
 * would sleep on (sig_for_thread).  Linux restarts such a call when no handler runs (ERESTARTNOHAND, restart_block):
 * gdb -p on a program in sleep() must not wake it early.  These calls restart with their arguments as they were (a
 * nanosleep sleeps its whole time again); the others restart anyway (call_restarts). */
static int ptr_nohand(long nr)
{
    return nr == 7 || nr == 23 || nr == 34 || nr == 35 || nr == 219 || nr == 230 || nr == 232 || nr == 270 || nr == 271 || nr == 281;
}
/* a wait parked on an AP (sleep_park, a lane's poll) ends with -EINTR there and never passes ptr_sys_exit: its unpark
 * notes the call here, on any CPU, by tid */
static struct { int tid; long nr; } ptr_cutnr[1024];
static void ptr_cut(struct uthread *t, long nr)
{
    if (!ptr_traced(t) || !ptr_nohand(nr)) return;
    ptr_cutnr[(unsigned)t->tid & 1023].nr = nr;
    __atomic_store_n(&ptr_cutnr[(unsigned)t->tid & 1023].tid, t->tid, __ATOMIC_RELEASE);
}
static void ptr_uncut(struct uthread *t, struct ptr_e *e)
{
    if (ptr_cutnr[(unsigned)t->tid & 1023].tid == t->tid) ptr_cutnr[(unsigned)t->tid & 1023].tid = 0;
    if (e) INR(e) = -1;
}
/* A relative sleep a stop cut short sleeps on to the end it had: it restarts as restart_syscall (219), as Linux's
 * ERESTART_RESTARTBLOCK does, and not as the call again (which slept its whole time once more: gdb -p, then detach).
 * Its end is noted by tid where it was cut short (sleep_until on CPU 0, ux_unpark_kick on an AP); end 0: an absolute
 * one, which the call itself restarts.  Its own array: ptr_e and ptr_cutnr keep their sizes (linux.ko goes in live) */
static struct { int tid; int armed; uint64_t end, urem; } ptr_rs[1024];
static void ptr_sleep_end(struct uthread *t, uint64_t end, uint64_t urem)
{
    if (!ptr_traced(t)) return;
    unsigned i = (unsigned)t->tid & 1023;
    ptr_rs[i].armed = 0;
    ptr_rs[i].end = end;
    ptr_rs[i].urem = urem;
    __atomic_store_n(&ptr_rs[i].tid, t->tid, __ATOMIC_RELEASE);
}
static long ptr_restart_sleep(struct uthread *t)
{
    unsigned i = (unsigned)t->tid & 1023;
    if (ptr_rs[i].tid != t->tid || !ptr_rs[i].armed || !ptr_rs[i].end) return -EINTR;     /* nothing to go on with */
    uint64_t end = ptr_rs[i].end, urem = ptr_rs[i].urem;
    ptr_rs[i].tid = 0;
    return sleep_until(t, end, urem, 1);
}
static void ptr_restart(struct uthread *t, struct ptr_e *e)
{
    long nr = INR(e);
    unsigned i = (unsigned)t->tid & 1023;
    if (nr < 0 && ptr_cutnr[i].tid == t->tid) nr = ptr_cutnr[i].nr;
    if (nr >= 0 && ptr_nohand(nr) && (long)t->regs.rax == -EINTR && t->restart_nr < 0) {     /* ptr_inr is 0 after a swap */
        if ((nr == 35 || nr == 230 || nr == 219) && ptr_rs[i].tid == t->tid && ptr_rs[i].end) {
            ptr_rs[i].armed = 1;
            t->restart_nr = 219;
        } else t->restart_nr = nr;
    }
    ptr_uncut(t, e);
}

/* ux_check's round for a traced thread: -1 parked (ux_check returns), 0 another round, 1 done */
static int ptr_round(struct uthread *t)
{
    struct ptr_e *e = ptr_find(t->tid);
    if (!e) return 2;                                   /* not traced (any more): ux_check's own way */
    if (e->state == PS_DETACH) { ptr_resumed(t, e); return 2; }
    volatile uint32_t *pp = (volatile uint32_t *)proc_sigpend_ptr(t->p);
    if (ptr_killed(t)) ux_fatal(t, SIGKILL);
    if (e->interrupt) {                                 /* PTRACE_INTERRUPT */
        e->interrupt = 0;
        e->sig = 0;
        ptr_si(e, SIGTRAP, SIGTRAP | (PTRACE_EVENT_STOP << 8), 0, 0);
        return ptr_stop(t, e, (SIGTRAP << 8) | (PTRACE_EVENT_STOP << 16) | 0x7F, 1) < 0 ? -1 : 0;
    }
    int s, code, fault;
    uint64_t addr;
    uint64_t tp = t->sigpend & ~(t->sigmask & ~UNBLOCKABLE);
    if (tp) {
        s = __builtin_ctzll(tp) + 1;
        t->sigpend &= ~SIGB(s);
        if (e->fault_sig == s) { code = e->fault_code; addr = e->fault_addr; fault = 1; e->fault_sig = 0; }
        else { code = -6; addr = (uint64_t)proc_pid(t->p); fault = 0; }                    /* SI_TKILL */
    } else {
        uint32_t blocked = (uint32_t)(t->sigmask << 1) & ~((1u << SIGKILL) | (1u << SIGSTOP));
        uint32_t pend = *pp & ~blocked & ~1u;
        if (!pend) { ptr_restart(t, e); return 1; }
        s = __builtin_ctz(pend);                        /* proc.c: bit s is signal s */
        __atomic_and_fetch(pp, ~(1u << s), __ATOMIC_SEQ_CST);
        code = s == SIGCHLD;
        addr = (uint64_t)t->up->si_from[s & 31];
        fault = 0;
    }
    if (s == SIGKILL) ux_fatal(t, SIGKILL);
    if (e->dsig == s) {                                 /* the tracer's choice: delivered now, no new stop */
        e->dsig = 0;
        code = e->dcode; addr = e->daddr; fault = e->dfault;
    } else {
        int st = (s << 8) | 0x7F;
        if (e->initial && s == SIGSTOP) {               /* an auto-attached child's first stop */
            e->initial = 0;
            if (e->seized) st |= PTRACE_EVENT_STOP << 16;
        }
        e->sig = s;
        e->dcode = code; e->daddr = addr; e->dfault = fault;
        ptr_si(e, s, code, addr, fault);
        return ptr_stop(t, e, st, 1) < 0 ? -1 : 0;     /* the signal comes back as dsig if the tracer passes it on */
    }
    uint64_t h = t->up->sa[s].handler;
    if (fault && h == 1) ux_fatal(t, s);                /* as Linux: an ignored fault is not ignored */
    if (h == 1 || (h == 0 && (sig_default_ignored(s) || s == SIGSTOP || s == SIGTSTP || s == PTR_SIGTTIN || s == PTR_SIGTTOU)))
        return 0;
    if (h == 0) ux_fatal(t, s);
    ptr_uncut(t, e);                                    /* a handler runs: the call stays cut short (EINTR), as Linux */
    ln_tc_sig(t);
    if (sig_frame(t, s, code, addr, fault)) ux_fatal(t, SIGSEGV);
    return 1;
}

/* ux_fault: a fault of a traced thread goes to its tracer first (a thread signal that ux_check stops for).
 * 1: taken (queued, or a stray single step after a detach dropped) */
static int ptr_fault(struct uthread *t, int sig, int code, uint64_t addr)
{
    struct ptr_e *e = ptr_find(t->tid);
    if (!e) return 0;
    if (e->state == PS_DETACH) {
        int step = sig == SIGTRAP && e->tf;
        t->regs.rflags &= ~PTR_TF;
        ptr_free(e);
        return step;
    }
    if (e->tf) { t->regs.rflags &= ~PTR_TF; e->tf = 0; }
    e->fault_sig = sig;
    e->fault_code = code;
    e->fault_addr = addr;
    t->sigmask &= ~SIGB(sig);                           /* as force_sig: a fault is never left blocked */
    t->sigpend |= SIGB(sig);
    return 1;
}

/* ux_syscall: the enter stop (PTRACE_SYSCALL).  *nr may change (the tracer's orig_rax); 1: skip the call (orig_rax -1) */
static int ptr_sys_enter(struct uthread *t, long *nr)
{
    struct ptr_e *e = ptr_find(t->tid);
    ptr_uncut(t, 0);                                    /* a new call: what an earlier one noted is over */
    if (*nr != 219 && ptr_rs[(unsigned)t->tid & 1023].tid == t->tid) ptr_rs[(unsigned)t->tid & 1023].tid = 0;
    if (!e || e->state != PS_RUN) return 0;
    if (e->skip_enter) { e->skip_enter = 0; return 0; }
    if (e->mode != PM_SYSCALL) return 0;
    int good = (e->opts & PTRACE_O_TRACESYSGOOD) ? 0x80 : 0;
    e->orig_rax = *nr;
    e->insys = 1;
    e->sig = 0;
    t->regs.rax = (uint64_t)(int64_t)-ENOSYS;           /* as Linux shows it at the enter stop */
    ptr_si(e, SIGTRAP, SIGTRAP | good, 0, 0);
    ptr_stop(t, e, ((SIGTRAP | good) << 8) | 0x7F, 0);
    if (ptr_killed(t)) return 1;
    if (e->state == PS_FREE || e->tid != t->tid) return 0;     /* detached meanwhile: the call as it was */
    long n = e->orig_rax;
    e->insys = 3;                                       /* in the call: the exit stop comes, a skipped call's too */
    if (n < 0) return 1;                                /* the tracer skipped it: rax is what it left there */
    *nr = n;
    t->regs.rax = (uint64_t)n;
    return 0;
}
/* ux_syscall, after the call: the exit stop, or a single step's trap right after the syscall instruction */
static void ptr_sys_exit(struct uthread *t, long nr)
{
    struct ptr_e *e = ptr_find(t->tid);
    if (!e || e->state != PS_RUN) return;
    INR(e) = (long)t->regs.rax == -EINTR && t->restart_nr < 0 && ptr_nohand(nr) ? nr : -1;
    int was = e->insys;
    e->insys = 0;
    if (e->mode == PM_SYSCALL && was == 3) {
        int good = (e->opts & PTRACE_O_TRACESYSGOOD) ? 0x80 : 0;
        e->orig_rax = nr;
        e->insys = 2;
        e->sig = 0;
        ptr_si(e, SIGTRAP, SIGTRAP | good, 0, 0);
        ptr_stop(t, e, ((SIGTRAP | good) << 8) | 0x7F, 0);
        if (e->state != PS_FREE && e->tid == t->tid) { e->insys = 0; e->orig_rax = -1; }
        return;
    }
    e->orig_rax = -1;
    if (e->mode == PM_STEP && e->tf) ptr_fault(t, SIGTRAP, 2 /* TRAP_TRACE */, t->regs.rip);
}

/* an event stop where it happens (exec, clone, fork, vfork) */
static void ptr_event(struct uthread *t, int ev, uint64_t msg)
{
    struct ptr_e *e = ptr_find(t->tid);
    if (!e || e->state != PS_RUN) return;
    e->eventmsg = msg;
    e->sig = 0;
    ptr_si(e, SIGTRAP, SIGTRAP | (ev << 8), 0, 0);
    ptr_stop(t, e, (SIGTRAP << 8) | (ev << 16) | 0x7F, 0);
}

/* execve worked: PTRACE_EVENT_EXEC, or the old way, a SIGTRAP */
static void ptr_exec(struct uthread *t)
{
    struct ptr_e *e = ptr_find(t->tid);
    if (!e) return;
    e->dsig = 0;
    if (e->opts & PTRACE_O_TRACEEXEC) { ptr_event(t, PTRACE_EVENT_EXEC, (uint64_t)t->tid); return; }
    e->fault_sig = SIGTRAP;                             /* SI_USER, as Linux's send_sig after exec */
    e->fault_code = 0;
    e->fault_addr = 0;
    t->sigpend |= SIGB(SIGTRAP);
}

/* ux_clone made n: the child is traced too when the options say so (it starts with a stop).  The parent's event, or 0 */
static int ptr_clone_child(struct uthread *t, struct uthread *n, int npid, uint64_t flags)
{
    struct ptr_e *e = ptr_find(t->tid);
    if (!e || (flags & PTR_CLONE_UNTRACED)) return 0;
    int ev, opt;
    if (flags & CLONE_THREAD) { ev = PTRACE_EVENT_CLONE; opt = PTRACE_O_TRACECLONE; }
    else if (flags & CLONE_VFORK) { ev = PTRACE_EVENT_VFORK; opt = PTRACE_O_TRACEVFORK; }
    else if ((flags & 0xFF) == SIGCHLD) { ev = PTRACE_EVENT_FORK; opt = PTRACE_O_TRACEFORK; }
    else { ev = PTRACE_EVENT_CLONE; opt = PTRACE_O_TRACECLONE; }
    if (!(e->opts & opt)) return 0;
    struct ptr_e *c = ptr_new(n->tid, npid, e->tracer);
    if (!c) return 0;
    c->opts = e->opts;
    c->seized = e->seized;
    if (c->seized) c->interrupt = 1;                    /* Linux: PTRACE_EVENT_STOP with SIGTRAP, no SIGSTOP */
    else { c->initial = 1; n->sigpend |= SIGB(SIGSTOP); }
    return ev;
}
#define PTRACE_O_TRACEVFORKDONE 0x20
#define PTRACE_EVENT_VFORK_DONE 5
/* exit and exit_group: PTRACE_EVENT_EXIT before the thread goes, its registers still there (strace ends the call with "= ?").
 * exit_group sends it for the thread that called it; the others end without it */
#define PTRACE_O_TRACEEXIT      0x40
#define PTRACE_EVENT_EXIT       6
static void ptr_exit_event(struct uthread *t, int status)
{
    struct ptr_e *e = ptr_find(t->tid);
    if (e && (e->opts & PTRACE_O_TRACEEXIT) && !t->up->exiting) ptr_event(t, PTRACE_EVENT_EXIT, (uint64_t)(uint32_t)status);
}
static void ptr_vfork_done(struct uthread *t, int pid)  /* the vfork child let its parent go (exec or exit) */
{
    struct ptr_e *e = ptr_find(t->tid);
    if (e && (e->opts & PTRACE_O_TRACEVFORKDONE)) ptr_event(t, PTRACE_EVENT_VFORK_DONE, (uint64_t)pid);
}
static int ptr_intr(struct uthread *t)                  /* sig_for_thread: PTRACE_INTERRUPT ends a wait */
{
    struct ptr_e *e = ptr_find(t->tid);
    return e && e->interrupt;
}
static void ptr_forget(int tid)                         /* a child that did not come to be */
{
    struct ptr_e *e = ptr_find(tid);
    if (e) ptr_free(e);
}

/* ux_thread_end: a traced thread ends (its tracer hears of it), a tracer's process ends (its tracees go on alone) */
static void ptr_gone(struct uthread *t)
{
    struct ptr_e *e = ptr_find(t->tid);
    int main = t == t->up->main;
    if (e) {
        if (e->tf) t->regs.rflags &= ~PTR_TF;
        if (e->state == PS_DETACH || (main && proc_ppid(t->p) == e->tracer)) ptr_free(e);   /* its parent: wait4 as for any child */
        else {
            e->status = t->up->exiting ? t->up->exiting - 1 : (t->exit_code & 0xFF) << 8;
            e->state = PS_GONE;
            e->reported = 0;
            ptr_notify(e);
        }
    }
    if (!main) return;
    int pid = proc_pid(t->p);
    for (int i = 0; i < PTR_MAX && ptr_n; i++) {
        struct ptr_e *x = &ptr_tab[i];
        if (x->state == PS_FREE || x->tracer != pid) continue;
        if (x->state == PS_GONE) { ptr_free(x); continue; }
        if (x->opts & PTRACE_O_EXITKILL) proc_kill(x->pid, SIGKILL);
        x->resume_sig = 0;
        x->mode = PM_CONT;
        x->state = PS_DETACH;
        waitq_wake_all(&x->wq);
        struct uthread *u = tid_find(x->tid);
        if (u) ptr_kick(u);
    }
}

/* ------------------------------------------------------------------ the tracer's wait4 */
static int ptr_has(int tracer)
{
    if (!ptr_n) return 0;
    for (int i = 0; i < PTR_MAX; i++)
        if (ptr_tab[i].state != PS_FREE && ptr_tab[i].state != PS_DETACH && ptr_tab[i].tracer == tracer) return 1;
    return 0;
}
/* a tracer's wait4/waitid: its tracees' stops and ends first, then its children as proc_wait sees them.
 * *trapped: the answer is a ptrace stop (waitid's CLD_TRAPPED) */
static int ptr_wait1(struct uthread *t, int pid, int *st, int opt, int *trapped);
static int ptr_wait(struct uthread *t, int pid, int *st, int opt, int *trapped)
{
    ptr_pw[(unsigned)t->tid & 1023] = t->tid;
    int r = ptr_wait1(t, pid, st, opt, trapped);
    ptr_pw[(unsigned)t->tid & 1023] = 0;
    ptr_undead(t);                                      /* its proc_wait calls never block, but a mark may have come */
    return r;
}
static int ptr_wait1(struct uthread *t, int pid, int *st, int opt, int *trapped)
{
    int me = proc_pid(t->p);
    *trapped = 0;
    for (;;) {
        int has = 0;
        for (int i = 0; i < PTR_MAX; i++) {
            struct ptr_e *e = &ptr_tab[i];
            if (e->state == PS_FREE || e->state == PS_DETACH || e->tracer != me) continue;
            if (pid > 0 && e->tid != pid) continue;     /* a group (0, < -1): every tracee (the core keeps no group per program) */
            has = 1;
            if (e->state == PS_STOP && !e->reported) {
                if (st) *st = e->status;
                if (!(opt & PROC_WNOWAIT)) e->reported = 1;
                *trapped = 1;
                return e->tid;
            }
            if (e->state == PS_GONE) {
                int id = e->tid;
                if (st) *st = e->status;
                if (!(opt & PROC_WNOWAIT)) ptr_free(e);
                return id;
            }
        }
        int child = pid;
        if (pid > 0 && has) {                           /* a tracee that is no child of ours: no proc_wait */
            struct uthread *u = tid_find(pid);
            if (!u || u->up->main != u || proc_ppid(u->p) != me) child = 0;
        }
        if (child) {
            int r = proc_wait(child, st, opt | PROC_WNOHANG);
            if (r > 0) { ptr_forget(r); return r; }
            if (r < 0 && r != -ECHILD) return r;
            if (r == -ECHILD && !has) return -ECHILD;
        } else if (!has) return -ECHILD;
        if (opt & PROC_WNOHANG) return 0;
        if (ux_wait(&ptr_wq, 100) == -EINTR) return -EINTR;    /* a child's end wakes its childq, not ours: looked at again */
    }
}

/* ------------------------------------------------------------------ memory */
static void ptr_mm_hold(struct mm *mm) { kspin_lock(&mm->lock); mm->users++; kspin_unlock(&mm->lock); }

/* write into another program's memory, also where it may not write itself (a breakpoint in its code): the page becomes
 * its own copy (a write fault with the area made writable for the moment), the bytes go in, the page is read-only again */
static int ptr_poke(struct mm *mm, uint64_t a, const void *src, size_t n)
{
    const uint8_t *s = src;
    while (n) {
        size_t c = PAGE_SIZE - (a & 0xFFF);
        if (c > n) c = n;
        if (ucopy_out(mm, a, s, c, 1)) {
            kspin_lock(&mm->lock);
            struct vma *v = mm_vma(mm, a);
            if (!v || v->start > a || (v->flags & VM_SHARED)) { kspin_unlock(&mm->lock); return -EIO; }
            uint32_t prot = v->prot;
            v->prot |= PROT_WRITE;
            kspin_unlock(&mm->lock);
            int r = vm_fault(mm, a & ~0xFFFull, 6, 1);
            kspin_lock(&mm->lock);
            uint64_t *pte = r ? 0 : pte_walk(mm, a, 0);
            int ok = pte && (*pte & PTE_P) && (*pte & PTE_RW);
            if (ok) {
                memcpy((uint8_t *)(uintptr_t)((*pte & PTE_ADDR) + (a & 0xFFF)), s, c);
                *pte |= PTE_A | PTE_D;
                if (!(prot & PROT_WRITE)) *pte &= ~PTE_RW;
            }
            v = mm_vma(mm, a);
            if (v && v->start <= a) v->prot = prot;
            kspin_unlock(&mm->lock);
            tlb_shootdown(mm);
            if (!ok) return -EIO;
        }
        a += c;
        s += c;
        n -= c;
    }
    return 0;
}

/* /proc/PID/mem and process_vm_*: the process's memory at off; bytes moved, or -EIO */
static long ptr_mem_io(int pid, uint64_t off, void *buf, size_t n, int write)
{
    struct uthread *u = tid_find(pid);
    if (!u || !u->up || !u->up->mm || u->up->exiting) return -EIO;
    struct mm *mm = u->up->mm;
    ptr_mm_hold(mm);
    size_t done = 0;
    while (done < n) {
        uint64_t a = off + done;
        size_t c = PAGE_SIZE - (a & 0xFFF);
        if (c > n - done) c = n - done;
        if (a < USER_MIN || a >= USER_TOP) break;
        int r = write ? ptr_poke(mm, a, (const uint8_t *)buf + done, c) : ucopy_in(mm, (uint8_t *)buf + done, a, c, 1);
        if (r) break;
        done += c;
    }
    mm_put(mm);
    return done ? (long)done : -EIO;
}

struct pmem { int pid; uint64_t pos; };
static ssize_t pmem_read(void *o, void *buf, size_t n, int ff)
{
    (void)ff;
    struct pmem *m = o;
    long r = ptr_mem_io(m->pid, m->pos, buf, n, 0);
    if (r > 0) m->pos += (uint64_t)r;
    return r;
}
static ssize_t pmem_write(void *o, const void *buf, size_t n, int ff)
{
    (void)ff;
    struct pmem *m = o;
    long r = ptr_mem_io(m->pid, m->pos, (void *)(uintptr_t)buf, n, 1);
    if (r > 0) m->pos += (uint64_t)r;
    return r;
}
static int64_t pmem_seek(void *o, int64_t off, int whence)
{
    struct pmem *m = o;
    if (whence == SEEK_SET) m->pos = (uint64_t)off;
    else if (whence == SEEK_CUR) m->pos += (uint64_t)off;
    else return -EINVAL;
    return (int64_t)m->pos;
}
static int pmem_poll(void *o) { (void)o; return KP_IN | KP_RDNORM | KP_OUT; }
static int pmem_stat(void *o, struct vfs_stat *st) { (void)o; st->mode = S_IFREG | 0600; st->nlink = 1; st->size = 0; return 0; }
static void pmem_release(void *o) { kmfree(o); }
static const struct kobj_ops pmem_ops = {
    .name = "proc", .read = pmem_read, .write = pmem_write, .poll = pmem_poll, .stat = pmem_stat, .seek = pmem_seek,
    .release = pmem_release,
};
/* pread/pwrite of /proc/PID/mem (linux_fs.c, through ux_memfd_pio): -ENOSYS not one */
static long pmem_pio(int fd, uint64_t off, void *kbuf, size_t n, int write)
{
    struct pmem *m = proc_fd_obj(fd, &pmem_ops);
    if (!m) return -ENOSYS;
    if (write && (proc_fd_getflags(fd) & O_ACCMODE) == O_RDONLY) return -EBADF;
    return ptr_mem_io(m->pid, off, kbuf, n, write);
}
static long ptr_pio(int fd, uint64_t off, void *kbuf, size_t n, int write)   /* linux_fs.c: memfds and /proc/PID/mem */
{
    long r = pmem_pio(fd, off, kbuf, n, write);
    return r == -ENOSYS ? ux_memfd_pio(fd, off, kbuf, n, write) : r;
}

/* auxv: where elf_stack put it on the program's stack, by address space; fork copies the stack, so the place too */
#define PTR_AUXV_N 512
static struct { struct mm *mm; uint64_t at; } ptr_auxv[PTR_AUXV_N];
static unsigned ptr_auxv_next;
static void ux_auxv_note(struct mm *mm, uint64_t at)
{
    int k = -1;
    for (int i = 0; i < PTR_AUXV_N; i++) if (ptr_auxv[i].mm == mm) { k = i; break; }
    if (k < 0) k = (int)(ptr_auxv_next++ % PTR_AUXV_N);
    ptr_auxv[k].mm = mm;
    ptr_auxv[k].at = at;
}
static uint64_t ptr_auxv_at(struct mm *mm)
{
    for (int i = 0; i < PTR_AUXV_N; i++) if (ptr_auxv[i].mm == mm) return ptr_auxv[i].at;
    return 0;
}
static void ptr_auxv_fork(struct mm *from, struct mm *to)
{
    uint64_t at = ptr_auxv_at(from);
    if (at) ux_auxv_note(to, at);
}
static int ptr_auxv_text(struct uproc *up, char *b, size_t cap)
{
    uint64_t at = up->mm ? ptr_auxv_at(up->mm) : 0;
    size_t n = 0;
    if (!at) return 0;
    while (n + 16 <= cap) {
        uint64_t kv[2];
        if (ucopy_in(up->mm, kv, at + n, 16, 1)) break;
        memcpy(b + n, kv, 16);
        n += 16;
        if (!kv[0]) break;
    }
    return (int)n;
}

static int ptr_maps_text(struct uproc *up, char *b, size_t cap)
{
    struct mm *mm = up->mm;
    int o = 0;
    if (!mm) return 0;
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

/* /proc/PID/{mem,auxv,maps}, /proc/PID/task/TID/..., /proc/self/{mem,auxv}: an fd, or -ENOSYS (not one of these) */
static long ptr_proc_open(const char *abs, int flags, int cloexec)
{
    if (strncmp(abs, "/proc/", 6)) return -ENOSYS;
    const char *q = abs + 6;
    struct uthread *u = 0, *self = ux_cur();
    int numeric = 0;
    if (!strncmp(q, "self/", 5)) { u = self && self->up->main ? self->up->main : self; q += 5; }
    else if (!strncmp(q, "thread-self/", 12)) { u = self; q += 12; }
    else {
        int n = num_at(&q);
        if (n <= 0 || *q != '/') return -ENOSYS;
        q++;
        u = tid_find(n);
        numeric = 1;
    }
    if (!strncmp(q, "task/", 5)) {
        q += 5;
        int m = num_at(&q);
        if (m <= 0 || *q != '/' || !u) return -ENOSYS;
        q++;
        struct uthread *x = u->up->threads;
        while (x && x->tid != m) x = x->next;
        u = x;
    }
    int what = !strcmp(q, "mem") ? 1 : !strcmp(q, "auxv") ? 2 : !strcmp(q, "maps") && numeric ? 3 : 0;
    if (!what) return -ENOSYS;
    if (!u || !u->up) return -ENOENT;
    if (self && FENCED(self) && u->up != self->up) return -EACCES;    /* only its own (the fence decides before this) */
    if (flags & O_DIRECTORY) return -ENOTDIR;
    if (what == 1) {
        struct pmem *m = kzalloc(sizeof *m);
        if (!m) return -ENOMEM;
        m->pid = proc_pid(u->p);
        int fd = proc_fd_new_obj(&pmem_ops, m, (flags & O_ACCMODE) | (flags & O_NONBLOCK), cloexec);
        if (fd < 0) kmfree(m);
        return fd;
    }
    if ((flags & O_ACCMODE) != O_RDONLY) return -EACCES;
    size_t cap = what == 2 ? 1024 : 16384;
    if (what == 3 && u->up->mm) {
        size_t nv = 0;
        kspin_lock(&u->up->mm->lock);
        for (struct vma *v = u->up->mm->vmas; v; v = v->next) nv++;
        kspin_unlock(&u->up->mm->lock);
        if (nv * 100 + 1024 > cap) cap = nv * 100 + 1024;
    }
    struct ptext *x = kmalloc(sizeof *x + cap);
    if (!x) return -ENOMEM;
    int l = what == 2 ? ptr_auxv_text(u->up, x->t, cap) : ptr_maps_text(u->up, x->t, cap);
    x->n = l < 0 ? 0 : (size_t)l;
    x->pos = 0;
    int fd = proc_fd_new_obj(&ptext_ops, x, O_RDONLY | (flags & O_NONBLOCK), cloexec);
    if (fd < 0) kmfree(x);
    return fd;
}

/* process_vm_readv / process_vm_writev (310, 311): iovecs here and there */
static long ptr_vm_rw(struct uthread *t, int pid, uint64_t liov, uint64_t lcnt, uint64_t riov, uint64_t rcnt, uint64_t fl, int write)
{
    if (fl || lcnt > 1024 || rcnt > 1024) return -EINVAL;
    struct uthread *u = tid_find(pid);
    if (!u || !u->up || !u->up->mm) return -ESRCH;
    uint8_t *kb = kmalloc(PAGE_SIZE);
    if (!kb) return -ENOMEM;
    uint64_t li = 0, loff = 0, ri = 0, roff = 0, l[2] = { 0, 0 }, r[2] = { 0, 0 };
    long done = 0, res = 0;
    for (;;) {
        while (li < lcnt && loff >= l[1]) {
            if (ucopy_in(t->up->mm, l, liov + 16 * li, 16, 1)) { res = -EFAULT; goto out; }
            if (loff >= l[1]) { li++; loff = 0; l[1] = 0; }
            else break;
        }
        while (ri < rcnt && roff >= r[1]) {
            if (ucopy_in(t->up->mm, r, riov + 16 * ri, 16, 1)) { res = -EFAULT; goto out; }
            if (roff >= r[1]) { ri++; roff = 0; r[1] = 0; }
            else break;
        }
        if (li >= lcnt || ri >= rcnt) break;
        uint64_t c = l[1] - loff < r[1] - roff ? l[1] - loff : r[1] - roff;
        if (c > PAGE_SIZE) c = PAGE_SIZE;
        if (write) {
            if (ucopy_in(t->up->mm, kb, l[0] + loff, (size_t)c, 1)) { res = -EFAULT; break; }
            long w = ptr_mem_io(proc_pid(u->p), r[0] + roff, kb, (size_t)c, 1);
            if (w <= 0) { res = -EFAULT; break; }
            c = (uint64_t)w;
        } else {
            long w = ptr_mem_io(proc_pid(u->p), r[0] + roff, kb, (size_t)c, 0);
            if (w <= 0) { res = -EFAULT; break; }
            if (ucopy_out(t->up->mm, l[0] + loff, kb, (size_t)w, 1)) { res = -EFAULT; break; }
            c = (uint64_t)w;
        }
        done += (long)c;
        loff += c;
        roff += c;
        if (loff >= l[1]) { li++; loff = 0; l[1] = 0; }
        if (roff >= r[1]) { ri++; roff = 0; r[1] = 0; }
    }
out:
    kmfree(kb);
    return done ? done : res;
}

/* ------------------------------------------------------------------ registers */
/* A call a signal or a stop cut short, waiting to be restarted: the thread holds -EINTR (ux_check and ptr_restart go by
 * it); the tracer sees what Linux shows, the call in orig_rax and its restart code in rax (strace: "= ? ERESTARTSYS"):
 * 512 ERESTARTSYS (restart_nr: again unless a handler without SA_RESTART runs), 513 ERESTARTNOINTR (RS_ALWAYS),
 * 514 ERESTARTNOHAND (ptr_nohand: again unless a handler runs), 516 ERESTART_RESTARTBLOCK (a sleep: restart_syscall) */
static long ptr_cut_call(struct uthread *u, struct ptr_e *e, long *code)
{
    unsigned i = (unsigned)u->tid & 1023;
    if ((long)u->regs.rax != -EINTR) return -1;
    if (u->restart_nr >= 0) {
        long nr = u->restart_nr & ~RS_ALWAYS;
        *code = nr == 219 ? 516 : (u->restart_nr & RS_ALWAYS) ? 513 : 512;
        return nr;
    }
    long nr = INR(e);
    if (nr < 0 && ptr_cutnr[i].tid == u->tid) nr = ptr_cutnr[i].nr;
    if (nr < 0 || !ptr_nohand(nr)) return -1;
    *code = (nr == 35 || nr == 230 || nr == 219) && ptr_rs[i].tid == u->tid && ptr_rs[i].end ? 516 : 514;
    return nr;
}
static long ptr_orig_rax(struct uthread *u, struct ptr_e *e)
{
    long code, nr;
    if (e->insys) return e->orig_rax;
    if ((nr = ptr_cut_call(u, e, &code)) >= 0) return nr;
    if (u->restart_nr >= 0) return u->restart_nr & ~RS_ALWAYS;
    return -1;
}
static void ptr_regs_get(struct uthread *u, struct ptr_e *e, uint64_t *r)
{
    const struct uregs *g = &u->regs;
    r[0] = g->r15; r[1] = g->r14; r[2] = g->r13; r[3] = g->r12; r[4] = g->rbp; r[5] = g->rbx; r[6] = g->r11; r[7] = g->r10;
    r[8] = g->r9; r[9] = g->r8; r[10] = g->rax; r[11] = g->rcx; r[12] = g->rdx; r[13] = g->rsi; r[14] = g->rdi;
    long code;
    if (ptr_cut_call(u, e, &code) >= 0) r[10] = (uint64_t)-code;
    r[15] = (uint64_t)ptr_orig_rax(u, e);
    r[16] = e->parked ? ptr_rip(u->tid) : g->rip;
    r[17] = 0x33;                                       /* Linux's 64-bit user code selector: gdb tells 64-bit by it */
    r[18] = (g->rflags | 0x202) & ~(e->tf ? PTR_TF : 0);
    r[19] = g->rsp;
    r[20] = 0x2B;
    r[21] = u->fsbase;
    r[22] = u->gsbase;
    r[23] = r[24] = r[25] = r[26] = 0;                  /* ds es fs gs */
}
static int ptr_regs_set(struct uthread *u, struct ptr_e *e, const uint64_t *r)
{
    if (r[21] >= USER_TOP || r[22] >= USER_TOP) return -EIO;
    struct uregs *g = &u->regs;
    g->r15 = r[0]; g->r14 = r[1]; g->r13 = r[2]; g->r12 = r[3]; g->rbp = r[4]; g->rbx = r[5]; g->r11 = r[6]; g->r10 = r[7];
    g->r9 = r[8]; g->r8 = r[9]; g->rax = r[10]; g->rcx = r[11]; g->rdx = r[12]; g->rsi = r[13]; g->rdi = r[14];
    if (e->insys) e->orig_rax = (long)r[15];
    /* as Linux: a call is restarted only while rax holds a restart code and orig_rax the call; anything else (gdb's
     * orig_rax -1 when it moves the pc, strace's injected return) and it stays as written */
    long code = -(long)r[10], nr = (long)r[15];
    if (code >= 512 && code <= 516 && code != 515) {
        g->rax = (uint64_t)-EINTR;
        if (nr < 0) { u->restart_nr = -1; ptr_uncut(u, e); }
        else if (code <= 513) { ptr_uncut(u, e); u->restart_nr = nr | (code == 513 ? RS_ALWAYS : 0); }
        else { u->restart_nr = -1; ptr_uncut(u, e); INR(e) = nr; }       /* ptr_restart; a sleep's end stays in ptr_rs */
    } else if (e->insys != 1) {
        u->restart_nr = -1;
        ptr_uncut(u, e);
    }
    if (e->parked) ptr_rip_put(u->tid, r[16]);
    else g->rip = r[16];
    g->rflags = (r[18] & 0x250DD5ull) | 0x202 | (e->tf ? PTR_TF : 0);
    g->rsp = r[19];
    u->fsbase = r[21];
    u->gsbase = r[22];
    return 0;
}
static uint32_t ptr_get32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static void ptr_fp_set(struct uthread *u, const uint8_t *b)
{
    uint32_t mask = ptr_get32(u->fpu + 28);
    memcpy(u->fpu, b, 512);
    put32(u->fpu + 28, mask);                           /* the CPU's own MXCSR_MASK stays */
    put32(u->fpu + 24, ptr_get32(b + 24) & (mask ? mask : 0xFFBF));   /* a reserved MXCSR bit would fault in the kernel's restore */
    if (fpu_area_size() > 512) put64(u->fpu + 512, get64(u->fpu + 512) | 3);   /* XSTATE_BV: x87 and SSE come from here */
}

/* ------------------------------------------------------------------ ptrace(2) */
static long sys_ptrace(struct uthread *t, long req, int pid, uint64_t addr, uint64_t data)
{
    int me = proc_pid(t->p);
    struct mm *mm = t->up->mm;
    if (req == PTRACE_TRACEME) {
        if (ptr_find(t->tid)) return -EPERM;
        int pp = proc_ppid(t->p);
        if (pp <= 1 || !ptr_alive(pp)) return -EPERM;
        return ptr_new(t->tid, me, pp) ? 0 : -EAGAIN;
    }
    if (req == PTRACE_ATTACH || req == PTRACE_SEIZE) {
        struct uthread *u = tid_find(pid);
        if (!u || !u->up || u->up->exiting) return -ESRCH;
        if (u->up == t->up) return -EPERM;
        if (ptr_find(pid)) return -EPERM;
        if (req == PTRACE_SEIZE && (addr || (data & ~(uint64_t)PTRACE_O_MASK))) return -EIO;
        struct ptr_e *e = ptr_new(pid, proc_pid(u->p), me);
        if (!e) return -EAGAIN;
        if (clock_ms() - ptr_said >= 10000 || !ptr_said) {
            ptr_said = clock_ms();
            klog(KLOG_INFO, "linux: pid %d (%s) traces pid %d (%s)", me, proc_name(t->p), proc_pid(u->p), proc_name(u->p));
        }
        if (req == PTRACE_SEIZE) { e->seized = 1; e->opts = (uint32_t)data; }
        else ptr_thread_kill(u, SIGSTOP);
        return 0;
    }
    struct ptr_e *e = ptr_find(pid);
    if (!e || e->tracer != me || e->state == PS_GONE || e->state == PS_DETACH) return -ESRCH;
    struct uthread *u = tid_find(pid);
    if (!u) return -ESRCH;
    if (req == PTRACE_KILL) { proc_kill(e->pid, SIGKILL); return 0; }
    if (req == PTRACE_INTERRUPT) {
        if (!e->seized) return -EIO;
        if (e->state != PS_STOP) { e->interrupt = 1; ptr_kick(u); }
        return 0;
    }
    if (e->state != PS_STOP) return -ESRCH;              /* everything else asks for a stopped tracee */
    uint64_t w;
    switch (req) {
    case PTRACE_PEEKTEXT: case PTRACE_PEEKDATA:
        if (ptr_mem_io(e->pid, addr, &w, 8, 0) != 8) return -EIO;
        return ucopy_out(mm, data, &w, 8, 1) ? -EFAULT : 0;
    case PTRACE_POKETEXT: case PTRACE_POKEDATA:
        return ptr_mem_io(e->pid, addr, &data, 8, 1) == 8 ? 0 : -EIO;
    case PTRACE_PEEKUSER: {
        if ((addr & 7) || addr >= PTR_USER_SIZE) return -EIO;
        uint64_t r[PTR_USER_REGS];
        ptr_regs_get(u, e, r);
        w = addr < 8 * PTR_USER_REGS ? r[addr / 8] : 0;   /* the debug registers and the rest of struct user: 0 */
        return ucopy_out(mm, data, &w, 8, 1) ? -EFAULT : 0;
    }
    case PTRACE_POKEUSER: {
        if ((addr & 7) || addr >= PTR_USER_SIZE) return -EIO;
        if (addr >= PTR_DEBUGREG_AT) return data ? -EIO : 0;     /* no hardware debug registers: only 0 is taken */
        if (addr >= 8 * PTR_USER_REGS) return -EIO;
        uint64_t r[PTR_USER_REGS];
        ptr_regs_get(u, e, r);
        r[addr / 8] = data;
        return ptr_regs_set(u, e, r);
    }
    case PTRACE_GETREGS: {
        uint64_t r[PTR_USER_REGS];
        ptr_regs_get(u, e, r);
        return ucopy_out(mm, data, r, sizeof r, 1) ? -EFAULT : 0;
    }
    case PTRACE_SETREGS: {
        uint64_t r[PTR_USER_REGS];
        if (ucopy_in(mm, r, data, sizeof r, 1)) return -EFAULT;
        return ptr_regs_set(u, e, r);
    }
    case PTRACE_GETFPREGS:
        return ucopy_out(mm, data, u->fpu, 512, 1) ? -EFAULT : 0;
    case PTRACE_SETFPREGS: {
        uint8_t b[512];
        if (ucopy_in(mm, b, data, 512, 1)) return -EFAULT;
        ptr_fp_set(u, b);
        return 0;
    }
    case PTRACE_GETREGSET: case PTRACE_SETREGSET: {
        uint64_t iov[2];
        if (ucopy_in(mm, iov, data, 16, 1)) return -EFAULT;
        size_t want = addr == PTR_NT_PRSTATUS ? 8 * PTR_USER_REGS : addr == PTR_NT_PRFPREG ? 512 : 0;
        if (!want) return -EINVAL;                      /* NT_X86_XSTATE among them: gdb reads SSE with GETFPREGS then */
        size_t n = iov[1] < want ? (size_t)iov[1] : want;
        uint8_t b[512];
        if (req == PTRACE_GETREGSET) {
            if (addr == PTR_NT_PRSTATUS) ptr_regs_get(u, e, (uint64_t *)b);
            else memcpy(b, u->fpu, 512);
            if (ucopy_out(mm, iov[0], b, n, 1)) return -EFAULT;
            iov[1] = n;
            return ucopy_out(mm, data + 8, &iov[1], 8, 1) ? -EFAULT : 0;
        }
        if (n != want) return -EINVAL;
        if (ucopy_in(mm, b, iov[0], n, 1)) return -EFAULT;
        if (addr == PTR_NT_PRSTATUS) return ptr_regs_set(u, e, (const uint64_t *)b);
        ptr_fp_set(u, b);
        return 0;
    }
    case PTRACE_ARCH_PRCTL:                              /* addr: the value or where it goes, data: the code */
        if (data == 0x1003 || data == 0x1004) {
            w = data == 0x1003 ? u->fsbase : u->gsbase;
            return ucopy_out(mm, addr, &w, 8, 1) ? -EFAULT : 0;
        }
        if (data == 0x1002 || data == 0x1001) {
            if (addr >= USER_TOP) return -EPERM;
            if (data == 0x1002) u->fsbase = addr; else u->gsbase = addr;
            return 0;
        }
        return -EINVAL;
    case PTRACE_SETOPTIONS:
        if (data & ~(uint64_t)PTRACE_O_MASK) return -EINVAL;
        e->opts = (uint32_t)data;
        return 0;
    case PTRACE_GETEVENTMSG:
        return ucopy_out(mm, data, &e->eventmsg, 8, 1) ? -EFAULT : 0;
    case PTRACE_GETSIGINFO:
        return ucopy_out(mm, data, e->si, sizeof e->si, 1) ? -EFAULT : 0;
    case PTRACE_SETSIGINFO:
        return ucopy_in(mm, e->si, data, sizeof e->si, 1) ? -EFAULT : 0;
    case PTRACE_GETSIGMASK:
        if (addr != 8) return -EINVAL;
        return ucopy_out(mm, data, &u->sigmask, 8, 1) ? -EFAULT : 0;
    case PTRACE_SETSIGMASK:
        if (addr != 8) return -EINVAL;
        if (ucopy_in(mm, &w, data, 8, 1)) return -EFAULT;
        u->sigmask = w & ~UNBLOCKABLE;
        return 0;
    case PTRACE_CONT: case PTRACE_SYSCALL: case PTRACE_SINGLESTEP: case PTRACE_DETACH:
        if (data > 64) return -EIO;
        e->mode = req == PTRACE_SYSCALL ? PM_SYSCALL : req == PTRACE_SINGLESTEP ? PM_STEP : PM_CONT;
        e->resume_sig = (int)data;
        e->state = req == PTRACE_DETACH ? PS_DETACH : PS_RUN;
        waitq_wake_all(&e->wq);
        return 0;
    case PTRACE_LISTEN:
        return -EIO;                                    /* no group-stops here */
    }
    return -EIO;
}

/* kill(2) of a traced process.  A stop signal goes to its main thread, so that it is reported (the core's job-control
 * stop would park the process where no tracer sees it).  SIGCONT goes on to the core (a process stopped there before it
 * was traced goes on) and to the main thread too, which stops for it: strace seizes a child that stopped itself, sends
 * SIGCONT, and waits for that stop to begin tracing its calls (the core keeps a SIGCONT only when it is caught). */
#define PTR_SIGCONT 18
static long ptr_kill(struct uthread *t, int pid, int sig)
{
    (void)t;
    if (ptr_n && pid > 0 && (sig == SIGSTOP || sig == SIGTSTP || sig == PTR_SIGTTIN || sig == PTR_SIGTTOU || sig == PTR_SIGCONT)) {
        struct uthread *u = tid_find(pid);
        if (u && u->up && u->up->main == u && ptr_find(pid)) {
            if (sig != PTR_SIGCONT) { ptr_thread_kill(u, sig); return 0; }
            int r = proc_kill(pid, sig);
            if (!r && u->up->sa[PTR_SIGCONT].handler <= 1) ptr_thread_kill(u, sig);
            return r;
        }
    }
    return proc_kill(pid, sig);
}
