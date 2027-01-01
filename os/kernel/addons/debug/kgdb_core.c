/* kgdb_core.c -- the kernel debugger's breakpoints, stops and steps (kgdb.ko).
 * it includes nothing itself.  The rest of the add-on (the module, /proc/kgdb's file, which memory
 * may be read) is kgdb_mod.c.
 *
 * WHAT STOPS.  Only the kernel task that hits a breakpoint: it blocks in kdb_park (kdbhook.c) like a task that
 * waits, so the main loop, the network, the desktop and every other task go on, and the debugger's own program
 * (dv-kgdb, which speaks gdb's protocol) can answer.  A hit where the CPU must not block is never a stop: the main
 * loop (task 0: pollers, timers, the desktop), a CPU's own work (APs, offloads, the watchdog), an exception or NMI
 * stack, a panic, a task inside the disk layer's brackets (it may hold a disk lock that the main loop waits for), a
 * task whose functions on the stack take a spinlock before the call that led here (kg_lock_held), the debugger
 * program's own task.  Such a hit is counted (per breakpoint, and why) and stepped over: the breakpoint's byte goes
 * back for one instruction, which runs with the trap flag, and the #DB after it puts the 0xCC back.
 * WHAT NEVER HAPPENS.  No breakpoint in the trap path itself (refused when set; one hit there all the same, from a
 * function the list missed, is taken out for good and reported); no stop while the debugger is off; no stop that
 * outlives the debugger (kdb_park returns when the add-on goes, and the core takes every byte back).
 *
 * The includer defines first: kg_serialise() (after code changed), kg_dr6_read()/kg_dr6_clear(), kg_mem_ok(addr,
 * len, write) (memory the debugger may touch: RAM, mapped, cached) and kg_mod_code(m, addr) (addr is in a code
 * section of the add-on m as loaded). */

#define KG_CPUS       32
#define KG_MAX_PARK   32
#define KG_MAX_STEP   64
#define KG_MAX_NOTE   32
#define KG_RECENT     32
#define KG_TF         0x100ull
#define KG_QUIET_MS   15000                /* the controller says nothing this long: off */
#define KG_LIFT_MS    100                  /* a step over a breakpoint that never came back: the 0xCC goes back */

/* why a hit did not stop */
enum { W_OK, W_OFF, W_MAIN, W_BRIDGE, W_TASK, W_DISK, W_STACK, W_LOCK, W_FULL, W_N };
static const char *const kg_wname[W_N] = { "ok", "off", "main-loop-or-cpu-work", "debugger-program", "task",
                                           "disk-lock", "stack", "spinlock", "too-many-stopped" };

/* the stop's kind, as the bridge reports it */
#define KG_STOP_BP    1
#define KG_STOP_STEP  2
#define KG_HOW_CONT   1
#define KG_HOW_STEP   2

struct kg_bpx {                            /* the add-on's own side of kdb_bps[i] */
    uint32_t gen;                          /* new for every breakpoint put in this slot */
    uint32_t lifts;                        /* steps over it in flight */
    uint64_t lift_ms;
    uint64_t hits, stops, passed;
    uint64_t why[W_N];
    char sym[64];
};
struct kg_park {
    volatile int used;
    int tid;
    struct dbg_regs *r;                    /* its trap frame, on its own stack, while it waits */
    volatile int go;                       /* nonzero: carry on (kdb_park returns) */
    int how;                               /* KG_HOW_* */
    int reason;                            /* KG_STOP_* */
    uint64_t addr;
    int reported;                          /* the bridge has seen this stop */
    int logged;
    int bp;                                /* the breakpoint, -1 a step */
    uint64_t since_ms;
};
struct kg_step {
    volatile int used;
    int cpu, tid;
    int bp;                                /* lifted for this step, -1 none */
    uint32_t gen;
    int report;                            /* gdb's step: stop again after it */
    int pushf;                             /* the instruction is pushfq: TF must leave the pushed copy */
    uint64_t ms;
};
struct kg_note { int kind, tid; uint64_t addr; int why; };   /* kind: 1 removed, 2 left, 3 ran on after a step */

static struct kg_bpx kg_bpx[KDB_MAX_BP];
static struct kg_park kg_parks[KG_MAX_PARK];
static struct kg_step kg_steps[KG_MAX_STEP];
static struct kg_note kg_notes[KG_MAX_NOTE];
static int kg_nnotes;
static struct { uint64_t addr, ms; } kg_recent[KG_RECENT];
static unsigned kg_nrecent;
static kspinlock kg_lock;                  /* the tables above.  Held only around the add-on's own code and the never
                                            * list's functions (kg_never): a breakpoint hit with it held would wait for
                                            * it on the same CPU */
static volatile int kg_armed;
static int kg_force;                       /* stop even where a spinlock may be held (monitor force on) */
static int kg_ctl_pid;                     /* the program that turned it on (dv-kgdb) */
static uint64_t kg_ctl_ms;
static int kg_ctl_tids[8];                 /* its tasks: never stopped */
static volatile int kg_depth[KG_CPUS];
static uint64_t kg_wtotal[W_N];
static uint64_t kg_nstops, kg_nstray, kg_nnested, kg_nspurious, kg_nlost;
static volatile uint64_t kg_lockcache[64]; /* (pc << 2) | verdict + 1 */
static uint64_t kg_ent_lo, kg_ent_hi;      /* pm.asm and the entry area (up to uentry_text_end): never */
static uint64_t kg_self_lo, kg_self_hi;    /* this add-on's image: never */

/* functions on the trap path (and what the parkability check calls): no breakpoint may go there */
static const char *const kg_never[] = {
    "fault_report", "kdb_trap", "kdb_park", "kdb_bp_restore", "kdb_live", "go_cond", "fallback", "recently_restored",
    "mod_call", "mod_gcall", "mod_gcall_plain", "mod_fault", "mod_alive", "uxc_fault", "task_self", "task_in_main",
    "on_ap", "task_wait_until", "block", "back_to_main", "switch_to", "task_ctx_switch", "task_ctx_start",
    "check_canary", "now_us", "clock_us", "clock_ms", "clock_ns", "clock_tsc", "smp_cpu_index", "debug_ist_cpu",
    "debug_fault_panic", "debug_nmi", "panic", "livepatch_nmi", "ksym_format", "ksym_lookup", "ks_find",
    "ks_find_addr", "ks_key", "mod_addr_format", "mod_addr_fmt", "mod_of_addr", "kept_of_addr", "livepatch_format",
    "livepatch_code_at", "livepatch_code_name", "ksnprintf", "kvsnprintf", "task_dbg", "find", "kspin_lock",
    "kspin_unlock", "kspin_trylock", "memcpy", "memset", "memmove", "memcmp", "strcmp", "strlen", "mem_top", 0
};

static int kg_cpu(void)
{
    int c = smp_cpu_index();
    return c >= 0 && c < KG_CPUS ? c : 0;
}

/* ------------------------------------------------------------ small helpers (no library calls on the trap path) */
static int kg_has(const char *s, const char *w)
{
    for (; *s; s++) {
        int i = 0;
        while (w[i] && s[i] == w[i]) i++;
        if (!w[i]) return 1;
    }
    return 0;
}
static uint64_t kg_hexnum(const char *s, const char **end)
{
    uint64_t v = 0;
    for (;; s++) {
        int c = *s, d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (d < 0) break;
        v = v << 4 | (uint64_t)d;
    }
    if (end) *end = s;
    return v;
}

/* where addr is: "net:net_poll+0x12", "kmalloc+0x1c/0x2a0", "mod:fn(patch)+0x4/0x80": the function's start (and size,
 * 0 if not said), its name into fn (cap bytes, "" if none), its add-on's name into mod ("" the core).  -1: not code
 * the debugger knows (no function holds it, an old instance of an add-on). */
static int kg_where(uint64_t addr, uint64_t *start, uint64_t *size, char *fn, int fcap, char *mod, int mcap)
{
    char b[160];
    mod_addr_format(addr, b, (int)sizeof b);
    const char *plus = 0, *colon = 0;
    for (const char *s = b; *s; s++) {
        if (*s == '+' && s[1] == '0' && s[2] == 'x') plus = s;
        if (*s == ':' && !colon) colon = s;
    }
    if (!plus || b[0] == '0' || kg_has(b, "(old)")) return -1;
    const char *nb = colon && colon < plus ? colon + 1 : b, *e;
    if (colon && colon < plus) {                     /* "mod:fn..." */
        int n = (int)(colon - b);
        if (n >= mcap) n = mcap - 1;
        for (int i = 0; i < n; i++) mod[i] = b[i];
        mod[n] = 0;
    } else {
        mod[0] = 0;
        int i = 0;                                   /* "mod+0x12" (no function) or "fn+0x12/0x80" */
        while (b + i < plus && (b[i] == '_' || (b[i] >= 'a' && b[i] <= 'z') || (b[i] >= 'A' && b[i] <= 'Z') ||
                                (b[i] >= '0' && b[i] <= '9') || b[i] == '.' || b[i] == '(' || b[i] == ')' || b[i] == '-')) i++;
        if (b + i != plus) return -1;
    }
    int n = 0;
    for (const char *s = nb; s < plus && *s != '(' && n < fcap - 1; s++) fn[n++] = *s;
    fn[n] = 0;
    uint64_t off = kg_hexnum(plus + 3, &e);
    uint64_t sz = 0;
    if (e[0] == '/' && e[1] == '0' && e[2] == 'x') sz = kg_hexnum(e + 3, 0);
    if (!fn[0]) return -1;
    if (!colon || colon > plus) {                    /* the core's (or a core patch's): "fn+0x../0x.." */
        if (!sz) return -1;                          /* "mod+0x12": an add-on's code no function holds */
    }
    *start = addr - off;
    *size = sz;
    return 0;
}

/* the byte at a as the code has it: a breakpoint's 0xCC reads as the byte it covers */
static uint8_t kg_code_byte(uint64_t a)
{
    for (int i = 0; i < KDB_MAX_BP; i++)
        if (kdb_bps[i].state == KDB_BP_ARMED && kdb_bps[i].addr == a) return kdb_bps[i].orig;
    return *(volatile uint8_t *)(uintptr_t)a;
}
static void kg_code_copy(uint8_t *d, uint64_t a, int n)
{
    for (int i = 0; i < n; i++) d[i] = kg_code_byte(a + (uint64_t)i);
}

/* decode from start up to `to`: 1 a spinlock may be taken there (an exchange with memory, a call of a function whose
 * name has "lock" but not "unlock", "block" or "clock"), 0 none, -1 it does not decode or does not land on `to`.
 * calls: also check the call at `to` (a caller's frame: the call itself is before the return address). */
static int kg_scan(uint64_t start, uint64_t to)
{
    uint64_t a = start;
    if (to < start || to - start > 65536) return -1;
    while (a < to) {
        uint8_t w[16];
        struct kg_insn in;
        kg_code_copy(w, a, 16);
        if (kg_insn_decode(w, 16, a, &in) <= 0) return -1;
        if (in.kind & KGI_LOCK) return 1;
        if (in.kind & KGI_CALL) {
            char fn[64], mod[32];
            uint64_t s, z;
            if (!kg_where(in.target, &s, &z, fn, (int)sizeof fn, mod, (int)sizeof mod) && kg_has(fn, "lock") &&
                !kg_has(fn, "unlock") && !kg_has(fn, "block") && !kg_has(fn, "clock")) return 1;
        }
        a += (uint64_t)in.len;
    }
    return a == to ? 0 : -1;
}

/* is pc an instruction boundary of its function?  0 yes, -1 no or unknown */
static int kg_boundary(uint64_t start, uint64_t pc)
{
    uint64_t a = start;
    if (pc < start || pc - start > (1u << 20)) return -1;
    while (a < pc) {
        uint8_t w[16];
        struct kg_insn in;
        kg_code_copy(w, a, 16);
        if (kg_insn_decode(w, 16, a, &in) <= 0) return -1;
        a += (uint64_t)in.len;
    }
    return a == pc ? 0 : -1;
}

/* the function holding pc takes a spinlock before pc (the hit) or before the call that returns to pc: 1 yes or not
 * known, 0 no.  The answers are kept (kg_lockcache) until the breakpoints or the add-ons change. */
static int kg_fn_locks(uint64_t pc, int hit)
{
    uint64_t key = pc << 2, *slot = (uint64_t *)&kg_lockcache[(pc ^ (pc >> 6)) & 63];
    uint64_t c = __atomic_load_n(slot, __ATOMIC_RELAXED);
    if (c && (c & ~3ull) == key) return (int)(c & 3) - 1;
    uint64_t start, size;
    char fn[64], mod[32];
    int v;
    if (kg_where(pc, &start, &size, fn, (int)sizeof fn, mod, (int)sizeof mod)) v = 1;
    else {
        uint64_t to = pc;
        if (!hit) {                                   /* back to the call: a direct call is 5 bytes, an indirect 2 to 7 */
            uint8_t w[8];
            kg_code_copy(w, pc - 8, 8);
            if (w[3] == 0xE8) to = pc - 5;
            else to = pc;                              /* scan up to pc: the call is the last instruction before it */
        }
        v = kg_scan(start, to);
        if (v < 0 && !hit) v = kg_scan(start, pc);
        if (v < 0) v = 1;
    }
    __atomic_store_n(slot, key | (uint64_t)(v + 1), __ATOMIC_RELAXED);
    return v;
}
static void kg_lockcache_clear(void)
{
    for (int i = 0; i < 64; i++) __atomic_store_n(&kg_lockcache[i], 0, __ATOMIC_RELAXED);
}

/* the functions on the stopped task's stack, the trap's first: does one hold a spinlock?  Frame pointers; at a
 * function's first byte (or after its push %rbp) the caller's return address is at the stack's top. */
static int kg_lock_held(struct dbg_regs *r, uint64_t lo, uint64_t hi)
{
    uint64_t pc = r->rip, fp = r->rbp;
    if (kg_fn_locks(pc, 1)) return 1;
    uint64_t start, size;
    char fn[64], mod[32];
    if (!kg_where(pc, &start, &size, fn, (int)sizeof fn, mod, (int)sizeof mod)) {
        uint64_t ra = 0;
        if (pc == start && r->rsp >= lo && r->rsp + 8 <= hi) ra = *(volatile uint64_t *)(uintptr_t)r->rsp;
        else if (pc == start + 1 && kg_code_byte(start) == 0x55 && r->rsp + 16 <= hi) ra = *(volatile uint64_t *)(uintptr_t)(r->rsp + 8);
        if (ra && kg_fn_locks(ra, 0)) return 1;
    }
    for (int k = 0; k < 32; k++) {
        if (fp < lo || fp + 16 > hi || (fp & 7)) break;
        uint64_t ret = *(volatile uint64_t *)(uintptr_t)(fp + 8), nfp = *(volatile uint64_t *)(uintptr_t)fp;
        if (!ret) break;
        if (kg_fn_locks(ret, 0)) return 1;
        if (nfp <= fp) break;
        fp = nfp;
    }
    return 0;
}

static int kg_is_ctl_task(int tid)
{
    for (int i = 0; i < 8; i++)
        if (kg_ctl_tids[i] == tid) return 1;
    return 0;
}

static int kg_nparked(void)
{
    int n = 0;
    for (int i = 0; i < KG_MAX_PARK; i++) n += kg_parks[i].used != 0;
    return n;
}

/* may the task that trapped with r stop here?  W_OK, or why not */
static int kg_why_not(struct dbg_regs *r)
{
    if (!kg_armed) return W_OFF;
    if (task_in_main()) return W_MAIN;
    int tid = task_self();
    if (tid <= 0) return W_MAIN;
    if (kg_is_ctl_task(tid)) return W_BRIDGE;
    struct task_dbg d;
    if (task_dbg(tid, &d) || !d.self) return W_TASK;
    if (d.io_depth) return W_DISK;
    if (r->rsp < d.stack_lo || r->rsp >= d.stack_hi) return W_STACK;
    if (!kg_force && kg_lock_held(r, d.stack_lo, d.stack_hi)) return W_LOCK;
    if (kg_nparked() >= KG_MAX_PARK) return W_FULL;
    return W_OK;
}

/* ------------------------------------------------------------ the breakpoints' bytes (kg_lock held) */
static void kg_recent_add(uint64_t a)
{
    unsigned k = kg_nrecent++ % KG_RECENT;
    kg_recent[k].addr = a;
    kg_recent[k].ms = clock_ms();
}
static int kg_recent_has(uint64_t a)
{
    uint64_t now = clock_ms();
    for (int i = 0; i < KG_RECENT; i++)
        if (kg_recent[i].addr == a && now - kg_recent[i].ms < 2000) return 1;
    return 0;
}
static int kg_bp_find(uint64_t a)
{
    for (int i = 0; i < KDB_MAX_BP; i++)
        if (kdb_bps[i].state != KDB_BP_FREE && kdb_bps[i].addr == a) return i;
    return -1;
}
static void kg_note_add(int kind, int tid, uint64_t addr, int why)
{
    if (kg_nnotes >= KG_MAX_NOTE) return;
    kg_notes[kg_nnotes].kind = kind;
    kg_notes[kg_nnotes].tid = tid;
    kg_notes[kg_nnotes].addr = addr;
    kg_notes[kg_nnotes].why = why;
    kg_nnotes++;
}
/* out of the code for good */
static void kg_bp_drop(int i)
{
    kg_recent_add(kdb_bps[i].addr);
    kdb_bp_restore(i);
    kg_bpx[i].gen++;
    kg_bpx[i].lifts = 0;
}
static void kg_lift(int i)
{
    if (kg_bpx[i].lifts++ == 0 && kdb_bps[i].state == KDB_BP_ARMED) {
        volatile uint8_t *p = (volatile uint8_t *)(uintptr_t)kdb_bps[i].addr;
        if (*p == 0xCC) *p = kdb_bps[i].orig;
        kdb_bps[i].state = KDB_BP_LIFTED;
        kg_bpx[i].lift_ms = clock_ms();
        kg_serialise();
    }
}
static void kg_rearm(int i)
{
    if (kdb_bps[i].state != KDB_BP_LIFTED) return;
    volatile uint8_t *p = (volatile uint8_t *)(uintptr_t)kdb_bps[i].addr;
    if (*p == kdb_bps[i].orig) *p = 0xCC;
    kdb_bps[i].state = KDB_BP_ARMED;
    kg_bpx[i].lifts = 0;
    kg_serialise();
}
static void kg_unlift(int i, uint32_t gen)
{
    if (i < 0 || kg_bpx[i].gen != gen || !kg_bpx[i].lifts) return;
    if (--kg_bpx[i].lifts == 0) kg_rearm(i);
}

/* ------------------------------------------------------------ the trap */
/* one instruction with the trap flag; breakpoint i (or -1) is out of the code for it; report: gdb's step */
static long kg_step_over(struct dbg_regs *r, int i, int report)
{
    uint8_t w[16];
    struct kg_insn in;
    kg_code_copy(w, r->rip, 16);
    int ok = kg_insn_decode(w, 16, r->rip, &in) > 0, pushf = ok && (in.kind & KGI_PUSHF);
    if (ok && (in.kind & KGI_POPF) && kg_mem_ok(r->rsp, 8, 1))
        *(volatile uint64_t *)(uintptr_t)r->rsp |= KG_TF;    /* popfq would load TF off: the #DB after it comes all the same */
    kspin_lock(&kg_lock);
    struct kg_step *s = 0;
    for (int k = 0; k < KG_MAX_STEP && !s; k++)
        if (!kg_steps[k].used) s = &kg_steps[k];
    if (!s) {                                     /* no room for one more step at once: this breakpoint goes */
        if (i >= 0) {
            kg_bp_drop(i);
            kg_note_add(1, task_self(), r->rip, 0);
        }
        kg_nlost++;
        kspin_unlock(&kg_lock);
        return 1;
    }
    s->used = 1;
    s->cpu = kg_cpu();
    s->tid = task_self();
    s->bp = i;
    s->gen = i >= 0 ? kg_bpx[i].gen : 0;
    s->report = report;
    s->pushf = pushf;
    s->ms = clock_ms();
    if (i >= 0) kg_lift(i);
    kspin_unlock(&kg_lock);
    r->rflags |= KG_TF;
    return 1;
}

/* stop here until the bridge says go; then go on as it said */
static long kg_stop(struct dbg_regs *r, int reason, int bp)
{
    int tid = task_self();
    kspin_lock(&kg_lock);
    struct kg_park *p = 0;
    for (int k = 0; k < KG_MAX_PARK && !p; k++)
        if (!kg_parks[k].used) p = &kg_parks[k];
    if (!p) {
        kspin_unlock(&kg_lock);
        kg_wtotal[W_FULL]++;
        return bp >= 0 ? kg_step_over(r, bp, 0) : 1;
    }
    p->tid = tid;
    p->r = r;
    p->go = 0;
    p->how = KG_HOW_CONT;
    p->reason = reason;
    p->addr = r->rip;
    p->reported = 0;
    p->logged = 0;
    p->bp = bp;
    p->since_ms = clock_ms();
    p->used = 1;
    kg_nstops++;
    if (bp >= 0) kg_bpx[bp].stops++;
    kspin_unlock(&kg_lock);
    kg_depth[kg_cpu()]--;
    int rc = kdb_park(&p->go);
    kg_depth[kg_cpu()]++;
    kspin_lock(&kg_lock);
    int how = rc ? KG_HOW_CONT : p->how;
    if (rc && p->reported) kg_note_add(2, tid, r->rip, 0);
    p->used = 0;
    p->r = 0;
    int j = kg_bp_find(r->rip);
    if (j >= 0 && kdb_bps[j].state != KDB_BP_ARMED) j = -1;
    kspin_unlock(&kg_lock);
    if (how == KG_HOW_STEP || j >= 0) return kg_step_over(r, j, how == KG_HOW_STEP);
    return 1;
}

/* a trap inside the debugger's own path on this CPU (or of a task on its way into a stop): never stop, never step */
static long kg_nested(struct dbg_regs *r)
{
    kg_nnested++;
    if (r->vec == 3) {
        uint64_t a = r->rip - 1;
        int i, sp = 0;
        if (!kspin_trylock(&kg_lock)) {
            /* this CPU may hold it (an NMI's code hit a breakpoint inside our trap): the core's table alone */
            for (i = 0; i < KDB_MAX_BP; i++)
                if (kdb_bps[i].state != KDB_BP_FREE && kdb_bps[i].addr == a) { kdb_bp_restore(i); break; }
            if (i == KDB_MAX_BP && *(volatile uint8_t *)(uintptr_t)a == 0xCC) return 0;
            r->rip = a;
            return 1;
        }
        i = kg_bp_find(a);
        if (i >= 0) {
            kg_bp_drop(i);
            kg_note_add(1, task_self(), a, 1);
        } else sp = *(volatile uint8_t *)(uintptr_t)a != 0xCC && kg_recent_has(a);
        kspin_unlock(&kg_lock);
        if (i < 0 && !sp) return 0;
        r->rip = a;
        return 1;
    }
    if (kg_dr6_read() & 0x4000) {
        kg_dr6_clear();
        r->rflags &= ~KG_TF;
        return 1;
    }
    return 0;
}

static long kg_on_bp(struct dbg_regs *r)
{
    uint64_t a = r->rip - 1;
    kspin_lock(&kg_lock);
    int i = kg_bp_find(a);
    if (i < 0) {
        int sp = *(volatile uint8_t *)(uintptr_t)a != 0xCC && kg_recent_has(a);
        kspin_unlock(&kg_lock);
        if (!sp) return 0;                         /* an int3 of the code itself: the old way */
        kg_nspurious++;
        r->rip = a;
        return 1;
    }
    if (kdb_bps[i].state != KDB_BP_ARMED || *(volatile uint8_t *)(uintptr_t)a != 0xCC) {
        kspin_unlock(&kg_lock);                    /* lifted for another CPU's step: the instruction is back */
        r->rip = a;
        return 1;
    }
    kg_bpx[i].hits++;
    kspin_unlock(&kg_lock);
    r->rip = a;
    int why = kg_why_not(r);
    if (why == W_OK) return kg_stop(r, KG_STOP_BP, i);
    kg_bpx[i].passed++;
    kg_bpx[i].why[why]++;
    kg_wtotal[why]++;
    return kg_step_over(r, i, 0);
}

static long kg_on_db(struct dbg_regs *r)
{
    uint64_t dr6 = kg_dr6_read();
    if (!(dr6 & 0x4000)) return 0;                 /* not a single step (no hardware breakpoints here) */
    kg_dr6_clear();
    int cpu = kg_cpu(), tid = task_self();
    kspin_lock(&kg_lock);
    struct kg_step *s = 0;
    for (int k = 0; k < KG_MAX_STEP && !s; k++)
        if (kg_steps[k].used && kg_steps[k].tid == tid && (tid > 0 || kg_steps[k].cpu == cpu)) s = &kg_steps[k];
    int report = 0, pushf = 0;
    if (s) {
        kg_unlift(s->bp, s->gen);
        report = s->report;
        pushf = s->pushf;
        s->used = 0;
    }
    kspin_unlock(&kg_lock);
    if (!s) {
        if (!(r->rflags & KG_TF)) return 0;
        kg_nstray++;                               /* a step whose record went (the sweep), or TF from a pushfq */
        r->rflags &= ~KG_TF;
        return 1;
    }
    if (pushf && kg_mem_ok(r->rsp, 8, 1)) *(volatile uint64_t *)(uintptr_t)r->rsp &= ~KG_TF;
    r->rflags &= ~KG_TF;
    if (report) {
        int why = kg_why_not(r);
        if (why == W_OK) return kg_stop(r, KG_STOP_STEP, -1);
        kspin_lock(&kg_lock);
        kg_note_add(3, tid, r->rip, why);          /* it runs on: gdb hears where it went and why it did not stop */
        kspin_unlock(&kg_lock);
    }
    return 1;
}

static int kg_parking_self(void)
{
    int tid = task_self();
    if (tid <= 0) return 0;
    for (int i = 0; i < KG_MAX_PARK; i++)
        if (kg_parks[i].used && kg_parks[i].tid == tid) return 1;
    return 0;
}

/* kdbhook.c's call for every ring-0 #DB and #BP */
static long kg_trap(struct dbg_regs *r)
{
    int cpu = kg_cpu();
    if (kg_depth[cpu] || kg_parking_self()) return kg_nested(r);
    kg_depth[cpu]++;
    long rc = r->vec == 3 ? kg_on_bp(r) : r->vec == 1 ? kg_on_db(r) : 0;
    kg_depth[kg_cpu()]--;
    return rc;
}

/* ------------------------------------------------------------ the controller's side (a task: may log, allocate) */
/* every breakpoint out, every stopped task on its way */
static void kg_all_off(void)
{
    kspin_lock(&kg_lock);
    kg_armed = 0;
    for (int i = 0; i < KDB_MAX_BP; i++)
        if (kdb_bps[i].state != KDB_BP_FREE) kg_bp_drop(i);
    for (int i = 0; i < KG_MAX_PARK; i++)
        if (kg_parks[i].used) {
            kg_parks[i].how = KG_HOW_CONT;
            kg_parks[i].go = 1;
        }
    kg_nnotes = 0;
    kspin_unlock(&kg_lock);
    kg_lockcache_clear();
}

static int kg_never_name(const char *fn)
{
    for (int i = 0; kg_never[i]; i++)
        if (!strcmp(fn, kg_never[i])) return 1;
    return 0;
}

/* put a breakpoint at a: 0, or -errno with why */
static int kg_bp_set(uint64_t a, char *why, int cap)
{
    uint64_t start, size;
    char fn[64], mod[32];
    why[0] = 0;
    if (!kg_mem_ok(a, 1, 1) || kg_where(a, &start, &size, fn, (int)sizeof fn, mod, (int)sizeof mod)) {
        ksnprintf(why, (size_t)cap, "not in the code of the core or of a loaded add-on");
        return -EFAULT;
    }
    char b[160];
    mod_addr_format(a, b, (int)sizeof b);
    if (kg_has(b, "(patch)")) {
        ksnprintf(why, (size_t)cap, "%s is a live patch's code (a breakpoint goes where the core or an add-on was loaded)", fn);
        return -EPERM;
    }
    if ((a >= kg_ent_lo && a < kg_ent_hi) || (a >= kg_self_lo && a < kg_self_hi) || kg_never_name(fn)) {
        ksnprintf(why, (size_t)cap, "%s is on the debugger's own path (the trap, the stop, the task switch)", fn);
        return -EPERM;
    }
    if (size && a >= start + size) {
        ksnprintf(why, (size_t)cap, "past the end of %s", fn);
        return -EFAULT;
    }
    if (kg_boundary(start, a)) {
        ksnprintf(why, (size_t)cap, "not the start of an instruction of %s", fn);
        return -EINVAL;
    }
    char sym[sizeof kg_bpx[0].sym];                  /* made here: nothing outside the add-on runs under kg_lock */
    ksnprintf(sym, sizeof sym, "%s%s%s+0x%llx", mod, mod[0] ? ":" : "", fn, (unsigned long long)(a - start));
    struct module *m = 0;
    if (mod[0] && !(m = mod_find(mod))) {
        ksnprintf(why, (size_t)cap, "the add-on %s is not loaded", mod);
        return -ENOENT;
    }
    if (m && !kg_mod_code(m, a)) {
        ksnprintf(why, (size_t)cap, "not in a code section of %s", mod);
        return -EFAULT;
    }
    kspin_lock(&kg_lock);
    if (kg_bp_find(a) >= 0) { kspin_unlock(&kg_lock); return 0; }
    int i = -1;
    for (int k = 0; k < KDB_MAX_BP && i < 0; k++)
        if (kdb_bps[k].state == KDB_BP_FREE && !kg_bpx[k].lifts) i = k;
    volatile uint8_t *p = (volatile uint8_t *)(uintptr_t)a;
    int rc = 0;
    if (i < 0) rc = -ENOSPC;
    else if (*p == 0xCC) rc = -EEXIST;
    else {
        kg_bpx[i].gen++;
        kg_bpx[i].lifts = 0;
        kg_bpx[i].hits = kg_bpx[i].stops = kg_bpx[i].passed = 0;
        for (int w = 0; w < W_N; w++) kg_bpx[i].why[w] = 0;
        for (int k = 0; k < (int)sizeof sym; k++) kg_bpx[i].sym[k] = sym[k];
        kdb_bps[i].addr = a;
        kdb_bps[i].mod = m;
        kdb_bps[i].orig = *p;
        __atomic_store_n(&kdb_bps[i].state, (uint8_t)KDB_BP_ARMED, __ATOMIC_RELEASE);
        *p = 0xCC;
        kg_serialise();
    }
    kspin_unlock(&kg_lock);
    kg_lockcache_clear();
    if (rc == -ENOSPC) ksnprintf(why, (size_t)cap, "%d breakpoints at most", KDB_MAX_BP);
    if (rc == -EEXIST) ksnprintf(why, (size_t)cap, "the code has an int3 there itself");
    return rc;
}

static int kg_bp_clear(uint64_t a)
{
    kspin_lock(&kg_lock);
    int i = kg_bp_find(a);
    if (i >= 0) kg_bp_drop(i);
    kspin_unlock(&kg_lock);
    kg_lockcache_clear();
    return i >= 0 ? 0 : -ENOENT;
}

/* the poller's sweep: a step over a breakpoint whose #DB never came (popfq, a fault in the step) */
static void kg_sweep(void)
{
    uint64_t now = clock_ms();
    kspin_lock(&kg_lock);
    for (int k = 0; k < KG_MAX_STEP; k++)
        if (kg_steps[k].used && now - kg_steps[k].ms > KG_LIFT_MS) {
            kg_steps[k].used = 0;
            kg_nlost++;
        }
    for (int i = 0; i < KDB_MAX_BP; i++)
        if (kdb_bps[i].state == KDB_BP_LIFTED && now - kg_bpx[i].lift_ms > KG_LIFT_MS) {
            int busy = 0;
            for (int k = 0; k < KG_MAX_STEP; k++)
                if (kg_steps[k].used && kg_steps[k].bp == i && kg_steps[k].gen == kg_bpx[i].gen) busy = 1;
            if (!busy) kg_rearm(i);
        }
    kspin_unlock(&kg_lock);
}

/* the gdb register order: rax rbx rcx rdx rsi rdi rbp rsp r8-r15 rip eflags cs ss ds es fs gs.  avail: a bit for
 * each that is known.  0, or -ESRCH */
static int kg_regs(int tid, uint64_t *v, uint32_t *avail)
{
    *avail = 0;
    for (int i = 0; i < 24; i++) v[i] = 0;
    for (int i = 0; i < KG_MAX_PARK; i++) {
        struct kg_park *p = &kg_parks[i];
        if (!p->used || p->tid != tid || !p->r) continue;
        struct dbg_regs *r = p->r;
        uint64_t x[24] = { r->rax, r->rbx, r->rcx, r->rdx, r->rsi, r->rdi, r->rbp, r->rsp, r->r8, r->r9, r->r10, r->r11,
                           r->r12, r->r13, r->r14, r->r15, r->rip, r->rflags & 0xFFFFFFFF, r->cs, r->ss, 0, 0, 0, 0 };
        for (int k = 0; k < 24; k++) v[k] = x[k];
        *avail = 0xFFFFFF;
        return 0;
    }
    struct task_dbg d;
    if (task_dbg(tid, &d)) return -ESRCH;
    if (!d.rsp || d.rsp < d.stack_lo || d.rsp + 64 > d.stack_hi || !kg_mem_ok(d.rsp, 64, 0)) return 0;
    const volatile uint64_t *f = (const volatile uint64_t *)(uintptr_t)d.rsp;
    v[15] = f[0]; v[14] = f[1]; v[13] = f[2]; v[12] = f[3]; v[1] = f[4]; v[6] = f[5]; v[17] = f[6] & 0xFFFFFFFF; v[16] = f[7];
    v[7] = d.rsp + 64;
    v[18] = 8;
    v[19] = 0x10;
    *avail = 1u << 15 | 1u << 14 | 1u << 13 | 1u << 12 | 1u << 1 | 1u << 6 | 1u << 17 | 1u << 16 | 1u << 7 | 1u << 18 | 1u << 19;
    return 0;
}

/* a stopped task's register n (gdb's order) becomes val: 0, -EPERM (not stopped, or a register that stays) */
static int kg_setreg(int tid, int n, uint64_t val)
{
    for (int i = 0; i < KG_MAX_PARK; i++) {
        struct kg_park *p = &kg_parks[i];
        if (!p->used || p->tid != tid || !p->r) continue;
        struct dbg_regs *r = p->r;
        uint64_t *g[17] = { &r->rax, &r->rbx, &r->rcx, &r->rdx, &r->rsi, &r->rdi, &r->rbp, 0, &r->r8, &r->r9, &r->r10,
                            &r->r11, &r->r12, &r->r13, &r->r14, &r->r15, &r->rip };
        if (n >= 0 && n < 17 && g[n]) { *g[n] = val; return 0; }
        if (n == 17) {                            /* the arithmetic flags and DF only */
            uint64_t m = 0xCD5;
            r->rflags = (r->rflags & ~m) | (val & m);
            return 0;
        }
        return -EPERM;
    }
    return -EPERM;
}

/* go on: step a task one instruction (-1: none), let every other stopped one whose stop the bridge has seen carry on
 * (only: just that one) */
static int kg_resume(int step_tid, int only_tid)
{
    int n = 0;
    kspin_lock(&kg_lock);
    for (int i = 0; i < KG_MAX_PARK; i++) {
        struct kg_park *p = &kg_parks[i];
        if (!p->used || p->go) continue;
        if (p->tid == step_tid) { p->how = KG_HOW_STEP; p->go = 1; n++; }
        else if (only_tid < 0 && p->reported) { p->how = KG_HOW_CONT; p->go = 1; n++; }
        else if (p->tid == only_tid) { p->how = KG_HOW_CONT; p->go = 1; n++; }
    }
    kspin_unlock(&kg_lock);
    return n;
}

/* what the bridge has not heard yet: every task stopped now (fresh: the first time it hears of it), then what
 * happened since (breakpoints taken out, stopped tasks that left without a word, steps that ran on) */
struct kg_ev { int kind; int tid; int reason; uint64_t addr; int why; int fresh; };
#define KG_EV_STOP    1
#define KG_EV_REMOVED 2
#define KG_EV_LEFT    3
#define KG_EV_RANON   4
static int kg_events(struct kg_ev *ev, int max)
{
    int n = 0;
    kspin_lock(&kg_lock);
    for (int i = 0; i < KG_MAX_PARK && n < max; i++) {
        struct kg_park *p = &kg_parks[i];
        if (!p->used || p->go) continue;
        ev[n].kind = KG_EV_STOP;
        ev[n].tid = p->tid;
        ev[n].reason = p->reason;
        ev[n].addr = p->r ? p->r->rip : p->addr;
        ev[n].why = 0;
        ev[n].fresh = !p->reported;
        p->reported = 1;
        n++;
    }
    int k = 0;
    for (; k < kg_nnotes && n < max; k++, n++) {
        ev[n].kind = kg_notes[k].kind == 1 ? KG_EV_REMOVED : kg_notes[k].kind == 2 ? KG_EV_LEFT : KG_EV_RANON;
        ev[n].tid = kg_notes[k].tid;
        ev[n].reason = 0;
        ev[n].addr = kg_notes[k].addr;
        ev[n].why = kg_notes[k].why;
        ev[n].fresh = 1;
    }
    for (int j = k; j < kg_nnotes; j++) kg_notes[j - k] = kg_notes[j];
    kg_nnotes -= k;
    kspin_unlock(&kg_lock);
    return n;
}

/* is the task stopped by the debugger now (its registers are the trap's) */
static int kg_is_parked(int tid)
{
    for (int i = 0; i < KG_MAX_PARK; i++)
        if (kg_parks[i].used && !kg_parks[i].go && kg_parks[i].tid == tid) return 1;
    return 0;
}
