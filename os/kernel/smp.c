/* smp.c -- multi-core support.
 *
 * 1. Find the CPUs: the ACPI MADT ("APIC" table, reached through the RSDP in
 *    the BIOS area and the RSDT) lists one Local-APIC entry per CPU, plus the
 *    Local APIC's MMIO address (0xFEE00000 unless overridden).
 * 2. Start them: the classic INIT / STARTUP / STARTUP IPI sequence, broadcast
 *    to "all CPUs but me".  Each application processor (AP) wakes up in real
 *    mode at the trampoline (pm.asm, copied to 0x7000), goes through protected
 *    mode into long mode on the kernel's own page tables (CR3 from ap_cr3),
 *    takes the next index from ap_next, switches to its own 16 KB stack
 *    (pm.asm's ap_stacks) and lands in ap_main() below, which sets its PAT,
 *    checks EFER.LMA and counts itself.
 * 3. Use them: an AP sleeps in `hlt` with interrupts enabled only for that
 *    instant (the same race-free `sti; hlt` as the desktop) until the boot
 *    CPU publishes a job and sends the wake-up IPI (vector 0x40); it runs its
 *    share of the job, reports done and sleeps again.  Idle cores therefore
 *    cost the host nothing.
 *
 * Only the boot CPU (BSP) takes the 8259 PIC's interrupts (timer, keyboard,
 * mouse); the APs' LINT0/LINT1 stay masked as they come out of INIT. */
#include "smp.h"
#include "io.h"
#include "mem.h"
#include "task.h"          /* smp_cpu_index, smp_spawn_ap ... */
#include "debug_int.h"     /* debug_cpu_init, debug_ist_cpu */
#include "uproc.h"         /* the entry area, the APs' scheduler */
#include "clock.h"
#include "livepatch.h"     /* DV_NOPATCH */

#define AP_TRAMP       0x7000u     /* = AP_TRAMP in pm.asm (vector 0x07) */
#define IPI_WAKE       0x40        /* ipi_stub's vector (see idt_init) */
#define SPURIOUS_VEC   0xFF        /* spurious_stub's vector */

/* Local APIC registers (byte offsets) */
#define LAPIC_ID       0x020
#define LAPIC_TPR      0x080
#define LAPIC_EOI      0x0B0
#define LAPIC_SVR      0x0F0
#define LAPIC_ESR      0x280
#define LAPIC_ICR_LO   0x300
#define LAPIC_ICR_HI   0x310

/* read by the trampoline (pm.asm) */
volatile uint32_t ap_next = 1;           /* index 0 is the boot CPU */

extern char ap_tramp[], ap_tramp_end[];
extern volatile uint32_t lapic_eoi_reg;  /* pm.asm: where ipi_stub writes EOI */
extern volatile uint32_t ap_cr3;         /* pm.asm: the CR3 the APs load */
void idt_load(void);                     /* pm.asm: lidt the shared IDT */

#define MSR_EFER       0xC0000080u
#define EFER_LMA       (1u << 10)        /* long mode active */

static volatile uint32_t *lapic;
static int listed = 1;                   /* CPUs the MADT lists (enabled ones) */
static volatile int online = 1;          /* CPUs running, boot CPU included */
static volatile int in_long = 0;         /* of those, CPUs with EFER.LMA set */
static int ready = 1;                    /* CPUs that take work: online when
                                            smp_init finished (a straggler that
                                            comes up later never gets a share) */

/* the job being shared out (written by the BSP before job_gen moves) */
static void (*volatile job_fn)(int, int, void *);
static void *volatile job_arg;
static volatile int job_parts;
static volatile int job_left;            /* APs still working on it */
static volatile uint32_t job_gen;

/* which APs take part in smp_run, and the one-off jobs of
 * smp_spawn_ap (an AP runs its job instead of taking smp_run shares) */
/* each AP's part together with the job_gen it is for, in one word: an AP that notices
 * job N late (it sat N out: busy, or it called smp_run) could otherwise read the part CPU 0 is writing for
 * N+1 before N+1 is published, do it under N's number and again under N+1's: job_left went below 0 and
 * smp_run waited forever (a watchdog panic in smp_run from wm_compose, the e8b run) */
static volatile uint64_t job_slot[SMP_MAX_CPUS]; /* gen << 32 | part (0xFFFFFFFF = not in it) */
static void (*volatile ap_fn[SMP_MAX_CPUS])(void *);
static void *volatile ap_arg[SMP_MAX_CPUS];
static volatile int ap_busy[SMP_MAX_CPUS];
static volatile uint8_t cpu_apic[SMP_MAX_CPUS];  /* local APIC id of each CPU index */
static volatile uint32_t spawn_lock;
static volatile uint32_t ap_seen[SMP_MAX_CPUS];  /* the job_gen each AP has done */
/* kernel tasks may run on APs (task.c,
 * smp.tasks=1).  A task's stack does not say which CPU runs it, so each CPU
 * keeps its index in IA32_TSC_AUX and smp_cpu_index reads it with rdtscp
 * there.  An AP that runs a kernel task (or waits for the kernel lock to
 * run one) is in task mode: smp_run and smp_spawn_ap leave it out. */
int smp_tscaux_ok;                               /* rdtscp works, TSC_AUX set on every CPU */
volatile int smp_task_mig;                       /* task.c: tasks may run on APs */
volatile int smp_ap_in_task[SMP_MAX_CPUS];
static void tscaux_set(int idx)
{
    __asm__ volatile ("wrmsr" : : "c"(0xC0000103u), "a"((uint32_t)idx), "d"(0u));
}

static inline uint32_t lapic_read(uint32_t reg) { return lapic[reg / 4]; }
static inline void lapic_write(uint32_t reg, uint32_t v) { lapic[reg / 4] = v; }

int smp_cpus(void) { return ready; }

/* discord-perf: the core a CPU belongs to: its local APIC id without the bits that number the threads of one core.
 * uentry.c's choice of an idle AP keeps work off the busy cores (on the test laptop's Ryzen CPU 1 is CPU 0's second
 * thread) */
static int smt_shift = -1;
static void smt_cpuid(uint32_t leaf, uint32_t sub, uint32_t r[4])
{
    __asm__ volatile ("cpuid" : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3]) : "a"(leaf), "c"(sub));
}
static int smt_bits(void)
{
    uint32_t r[4], max;
    smt_cpuid(0, 0, r);
    max = r[0];
    if (r[1] == 0x68747541u) {                           /* "AuthenticAMD": family 17h on, threads of a core in 8000001E */
        smt_cpuid(0x80000000u, 0, r);
        if (r[0] >= 0x8000001Eu) {
            smt_cpuid(1, 0, r);
            uint32_t fam = (r[0] >> 8 & 15) + ((r[0] >> 8 & 15) == 15 ? (r[0] >> 20 & 255) : 0);
            if (fam >= 0x17) {
                smt_cpuid(0x8000001Eu, 0, r);
                uint32_t t = (r[1] >> 8 & 255) + 1;
                int s = 0;
                while ((1u << s) < t && s < 8) s++;
                return s;
            }
        }
    }
    if (max >= 0xB) {                                    /* Intel (and others): the SMT level of leaf 0Bh */
        smt_cpuid(0xB, 0, r);
        if ((r[2] >> 8 & 255) == 1 && (r[1] & 0xFFFF)) return (int)(r[0] & 31) > 8 ? 0 : (int)(r[0] & 31);
    }
    return 0;
}
int smp_cpu_core(int cpu);
int smp_cpu_core(int cpu)
{
    if (cpu < 0 || cpu >= SMP_MAX_CPUS || cpu >= ready) return -1;
    if (smt_shift < 0) smt_shift = smt_bits();
    return cpu_apic[cpu] >> smt_shift;
}

/* ------------------------------------------------------------ ACPI */
static int bytes_eq(const volatile uint8_t *p, const char *s, int n)
{
    for (int i = 0; i < n; i++) if (p[i] != (uint8_t)s[i]) return 0;
    return 1;
}

static int checksum_ok(const volatile uint8_t *p, uint32_t n)
{
    uint8_t sum = 0;
    for (uint32_t i = 0; i < n; i++) sum = (uint8_t)(sum + p[i]);
    return sum == 0;
}

static const volatile uint8_t *scan_rsdp(uint32_t from, uint32_t to)
{
    for (uint32_t a = from; a + 20 <= to; a += 16) {
        const volatile uint8_t *p = (const volatile uint8_t *)(uintptr_t)a;
        if (bytes_eq(p, "RSD PTR ", 8) && checksum_ok(p, 20)) return p;
    }
    return 0;
}

static uint32_t rd32(const volatile uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* an ACPI table through the RSDT, or 0 (also before mem_init, for trywd.c) */
const volatile uint8_t *smp_acpi_table(const char *sig);
const volatile uint8_t *smp_acpi_table(const char *sig)
{
    uint32_t ebda = (uint32_t)(*(volatile uint16_t *)0x40E) << 4;
    const volatile uint8_t *rsdp = 0;
    if (ebda >= 0x80000 && ebda < 0xA0000) rsdp = scan_rsdp(ebda, ebda + 1024);
    if (!rsdp) rsdp = scan_rsdp(0xE0000, 0x100000);
    if (!rsdp) { dbg_print("smp: no ACPI RSDP\n"); return 0; }
    const volatile uint8_t *rsdt = (const volatile uint8_t *)(uintptr_t)rd32(rsdp + 16);
    if (!bytes_eq(rsdt, "RSDT", 4) || !checksum_ok(rsdt, rd32(rsdt + 4))) {
        dbg_print("smp: bad RSDT\n");
        return 0;
    }
    uint32_t n = (rd32(rsdt + 4) - 36) / 4;
    for (uint32_t i = 0; i < n; i++) {
        const volatile uint8_t *t = (const volatile uint8_t *)(uintptr_t)rd32(rsdt + 36 + 4 * i);
        if (bytes_eq(t, sig, 4) && checksum_ok(t, rd32(t + 4))) return t;
    }
    dbg_print("smp: no such ACPI table: ");
    dbg_print(sig);
    dbg_print("\n");
    return 0;
}

/* ------------------------------------------------------------ IPIs */
static void icr_wait(void)
{
    for (int t = 0; t < 1000000 && (lapic_read(LAPIC_ICR_LO) & (1u << 12)); t++)
        __asm__ volatile ("pause");          /* delivery status: send pending */
}

/* destination shorthand 11 = all excluding self, level assert */
static void ipi_all_but_self(uint32_t low)
{
    icr_wait();
    lapic_write(LAPIC_ICR_HI, 0);
    lapic_write(LAPIC_ICR_LO, 0x000C4000u | low);
    icr_wait();
}

/* 1 if this CPU runs in long mode (EFER.LMA) */
static int long_mode_active(void)
{
    uint32_t lo, hi;
    __asm__ volatile ("rdmsr" : "=a"(lo), "=d"(hi) : "c"(MSR_EFER));
    return (lo & EFER_LMA) != 0;
}

/* ------------------------------------------------------------ the APs */
/* is there a job (smp_spawn_ap or smp_run) for this AP? */
static int ap_has_job(int idx)
{
    return ap_fn[idx] != 0 || job_gen != ap_seen[idx];
}
int sched_ap_run(int cpu, int (*job)(int cpu));   /* uentry.c */
void sched_ap_idle_time(int cpu, uint64_t us);
int task_ap_run(int cpu);                            /* task.c */

/* an AP in task mode waiting for the kernel lock does its share of
 * a smp_run job meanwhile (the caller may hold the lock and wait for it) */
static void ap_take_job(int idx)
{
    uint32_t g = __atomic_load_n(&job_gen, __ATOMIC_ACQUIRE);
    if (g == ap_seen[idx]) return;
    uint64_t sl = __atomic_load_n(&job_slot[idx], __ATOMIC_ACQUIRE);
    ap_seen[idx] = g;
    if ((uint32_t)(sl >> 32) != g) return;           /* not in job g (or the next one is being set up) */
    int parts = job_parts, part = (int)(uint32_t)sl;
    if (part >= 0 && part < parts) {
        job_fn(part, parts, job_arg);
        __atomic_sub_fetch(&job_left, 1, __ATOMIC_SEQ_CST);
    }
}

void smp_ap_poll_job(int idx)
{
    ap_take_job(idx);
}

/* one round of ap_main's loop, which itself is the old one until the restart.  It is in use at every stop,
 * but not for long: a change of it goes in with DV_INUSE_OK */
DV_NOPATCH(ap_round);
static __attribute__((noinline)) void ap_round(int idx)
{
    __asm__ volatile ("cli");
    void (*fn)(void *) = ap_fn[idx];                 /* a smp_spawn_ap job */
    if (fn) {
        sched_ap_away(idx, 1);                       /* no program threads during it */
        fn(ap_arg[idx]);
        sched_ap_away(idx, 0);
        ap_fn[idx] = 0;
        __atomic_store_n(&ap_busy[idx], 0, __ATOMIC_RELEASE);
        return;
    }
    if (job_gen == ap_seen[idx]) {                   /* nothing new */
        if (sched_ap_run(idx, ap_has_job))           /* program threads */
            return;
        if (task_ap_run(idx))                        /* kernel tasks CPU 0 offered */
            return;
        uint64_t t0 = clock_us();
        __asm__ volatile ("sti\n\thlt\n\tcli");       /* sleep */
        sched_ap_idle_time(idx, clock_us() - t0);
        return;
    }
    ap_take_job(idx);
}

DV_NOPATCH(ap_main);
void ap_main(int idx)
{
    idt_load();
    debug_cpu_init(idx);                             /* own TSS, IST stacks */
    mem_cpu_init();                                  /* same PAT as the boot CPU */
    lapic_write(LAPIC_TPR, 0);
    lapic_write(LAPIC_SVR, 0x100u | SPURIOUS_VEC);   /* software-enable */
    cpu_apic[idx] = (uint8_t)(lapic_read(LAPIC_ID) >> 24);
    uentry_cpu_init(idx);                            /* entry area, syscall MSRs, FPU, timer */
    if (smp_tscaux_ok) tscaux_set(idx);
    if (long_mode_active())
        __atomic_add_fetch(&in_long, 1, __ATOMIC_SEQ_CST);
    __atomic_add_fetch(&online, 1, __ATOMIC_SEQ_CST);

    ap_seen[idx] = job_gen;
    for (;;) ap_round(idx);
}

DV_NOPATCH(smp_run);
void smp_run(void (*fn)(int, int, void *), void *arg)
{
    int n = 1;                                       /* busy APs sit out */
    int me = smp_cpu_index();                        /* a task on an AP may call it: it does part 0 */
    uint32_t g = job_gen + 1;
    for (int i = 1; i < ready; i++) {
        int part = __atomic_load_n(&ap_busy[i], __ATOMIC_ACQUIRE) || i == me ? -1 : n++;
        __atomic_store_n(&job_slot[i], (uint64_t)g << 32 | (uint32_t)part, __ATOMIC_RELEASE);
    }
    if (n <= 1) { fn(0, 1, arg); return; }       /* (the slots name a job never published: ignored) */
    job_fn = fn;
    job_arg = arg;
    job_parts = n;
    job_left = n - 1;
    __atomic_store_n(&job_gen, g, __ATOMIC_SEQ_CST);     /* publish */
    ipi_all_but_self(IPI_WAKE);
    fn(0, n, arg);
    while (job_left) __asm__ volatile ("pause");
}

/* "smp: N CPUs online, M in long mode".  An AP counts itself in long mode
 * before it counts itself online, so M can only run ahead of N for a
 * straggler caught in between: clamp it. */
static void report(int want)
{
    int n = online, m = in_long;
    if (m > n) m = n;
    dbg_print("smp: ");
    dbg_dec((uint32_t)n);
    dbg_print(" CPUs online, ");
    dbg_dec((uint32_t)m);
    dbg_print(" in long mode");
    if (n < want) { dbg_print(" (expected "); dbg_dec((uint32_t)want); dbg_print(")"); }
    dbg_print("\n");
}

int smp_init(void)
{
    if (long_mode_active()) in_long = 1;            /* the boot CPU */
    {                                                /* rdtscp (CPUID 8000_0001 EDX 27) */
        uint32_t a, b, c, d;
        __asm__ volatile ("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0x80000000u), "c"(0));
        if (a >= 0x80000001u) {
            __asm__ volatile ("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0x80000001u), "c"(0));
            if (d & (1u << 27)) { tscaux_set(0); smp_tscaux_ok = 1; }
        }
    }
    const volatile uint8_t *madt = smp_acpi_table("APIC");
    if (!madt) { report(1); return online; }

    uint32_t base = rd32(madt + 36);
    int nids = 0, skipped = 0;
    uint32_t len = rd32(madt + 4);
    for (uint32_t off = 44; off + 2 <= len; ) {
        const volatile uint8_t *e = madt + off;
        uint8_t type = e[0], elen = e[1];
        if (elen < 2) break;
        if (type == 0 && elen >= 8 && (rd32(e + 4) & 1)) {      /* enabled Local APIC */
            if (nids < SMP_MAX_CPUS) nids++; else skipped++;
        } else if (type == 5 && elen >= 12) {                   /* LAPIC address override */
            if (rd32(e + 8) == 0) base = rd32(e + 4);
        }
        off += elen;
    }
    listed = nids ? nids : 1;
    lapic = (volatile uint32_t *)(uintptr_t)base;
    lapic_eoi_reg = base + LAPIC_EOI;

    uint32_t bsp_id = lapic_read(LAPIC_ID) >> 24;
    cpu_apic[0] = (uint8_t)bsp_id;
    dbg_print("smp: MADT lists ");
    dbg_dec((uint32_t)nids);
    dbg_print(" CPUs, local APIC at ");
    dbg_hex(base);
    dbg_print(", boot CPU APIC id ");
    dbg_dec(bsp_id);
    dbg_print("\n");
    if (skipped) { dbg_print("smp: ignoring "); dbg_dec((uint32_t)skipped); dbg_print(" CPUs past the limit\n"); }

    /* the boot CPU's APIC: software-enable it, spurious vector 0xFF, and
     * leave its LVTs as the BIOS set them (LINT0 = ExtINT carries the PIC) */
    lapic_write(LAPIC_SVR, (lapic_read(LAPIC_SVR) & ~0xFFu) | 0x100u | SPURIOUS_VEC);
    lapic_write(LAPIC_ESR, 0);
    if (listed < 2) { report(1); return online; }
    /* the APs' boot and IST stacks, for the CPUs listed only */
    if (debug_ap_reserve((listed > SMP_MAX_CPUS ? SMP_MAX_CPUS : listed) - 1) <= 0) {
        dbg_print("smp: no memory for the APs' stacks\n");
        report(1);
        return online;
    }

    /* the APs switch to long mode on the kernel's own page tables, which
     * mem.c keeps below 4 GiB (the trampoline loads CR3 in 32-bit code) */
    {
        uint64_t cr3;
        __asm__ volatile ("mov %%cr3, %0" : "=r"(cr3));
        ap_cr3 = (uint32_t)cr3;
    }

    /* copy the trampoline below 1 MB, then INIT, wait, STARTUP twice */
    {
        const char *s = ap_tramp;
        volatile char *d = (volatile char *)(uintptr_t)AP_TRAMP;
        while (s < ap_tramp_end) *d++ = *s++;
    }
    ipi_all_but_self(0x500);                      /* INIT */
    delay_us(10000);
    ipi_all_but_self(0x600 | (AP_TRAMP >> 12));   /* STARTUP, vector 0x07 */
    delay_us(200);
    ipi_all_but_self(0x600 | (AP_TRAMP >> 12));   /* again, per the MP spec */

    /* wait up to ~5 s for everyone the MADT listed (32 emulated CPUs on a
     * busy host take a while; a full house ends the wait at once) */
    int want = listed > SMP_MAX_CPUS ? SMP_MAX_CPUS : listed;
    for (int i = 0; i < 5000 && online < want; i++) delay_us(1000);
    ready = online;

    report(want);
    return online;
}

/* task.h's CPU helpers.  An AP always runs on its own pm.asm stack (or on
 * its IST stacks in an exception), so the stack pointer says which CPU this
 * is without touching the local APIC. */
extern uint8_t uentry_cpu[SMP_MAX_CPUS][UE_SIZE];   /* the entry stacks */
int smp_cpu_index(void)
{
    uint64_t sp;
    __asm__ volatile ("mov %%rsp, %0" : "=r"(sp));
    if (sp >= (uint64_t)(uintptr_t)ap_stacks && sp < (uint64_t)(uintptr_t)ap_stacks_end)
        return (int)((sp - (uint64_t)(uintptr_t)ap_stacks) >> 14) + 1;
    if (sp >= (uint64_t)(uintptr_t)uentry_cpu && sp < (uint64_t)(uintptr_t)uentry_cpu + sizeof uentry_cpu)
        return (int)((sp - (uint64_t)(uintptr_t)uentry_cpu) / UE_SIZE);
    int c = debug_ist_cpu(sp);
    if (c >= 0) return c;
    if (smp_task_mig) {                              /* a kernel task may be on any CPU */
        uint32_t lo, hi, aux;
        __asm__ volatile ("rdtscp" : "=a"(lo), "=d"(hi), "=c"(aux));
        (void)lo; (void)hi;
        return (int)(aux & 0xFF);
    }
    return 0;
}


/* a fixed-vector or NMI IPI to one CPU (physical destination) */
static void ipi_to(int cpu, uint32_t low)
{
    icr_wait();
    lapic_write(LAPIC_ICR_HI, (uint32_t)cpu_apic[cpu] << 24);
    lapic_write(LAPIC_ICR_LO, 0x00004000u | low);
    icr_wait();
}

/* a fixed-vector IPI to one CPU (wake-ups, kicks, TLB shootdowns) */
void smp_ipi(int cpu, int vec)
{
    if (!lapic || cpu < 0 || cpu >= ready) return;
    uint64_t f = kirq_save();
    ipi_to(cpu, (uint32_t)vec & 0xFF);
    kirq_restore(f);
}

int smp_spawn_ap(void (*fn)(void *arg), void *arg)
{
    if (!lapic || ready < 2) return -1;
    while (__atomic_exchange_n(&spawn_lock, 1, __ATOMIC_ACQUIRE)) __asm__ volatile ("pause");
    int cpu = -1;
    for (int i = ready - 1; i >= 1; i--) {
        if (!__atomic_load_n(&ap_busy[i], __ATOMIC_ACQUIRE) && !smp_ap_in_task[i]) {
            ap_busy[i] = 1;
            ap_arg[i] = arg;
            __atomic_store_n(&ap_fn[i], fn, __ATOMIC_RELEASE);
            cpu = i;
            break;
        }
    }
    __atomic_store_n(&spawn_lock, 0, __ATOMIC_RELEASE);
    if (cpu > 0) ipi_to(cpu, IPI_WAKE);
    return cpu;
}

int smp_ap_running(int cpu)
{
    return cpu > 0 && cpu < SMP_MAX_CPUS && __atomic_load_n(&ap_busy[cpu], __ATOMIC_ACQUIRE);
}

void smp_send_nmi(int cpu)
{
    if (lapic && cpu >= 0 && cpu < SMP_MAX_CPUS) ipi_to(cpu, 0x400);
}

void smp_halt_others(void)
{
    if (!lapic || online < 2) return;
    ipi_all_but_self(0x400);                         /* NMI: debug_nmi parks them */
}

volatile uint32_t *smp_lapic_base(void)
{
    return lapic;
}
