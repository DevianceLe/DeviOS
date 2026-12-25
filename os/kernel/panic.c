/* panic.c -- what the kernel does when it cannot go on: panic(), failed
 * asserts, unhandled ring-0 CPU exceptions and the watchdog's NMI all end
 * here (debug.h, "WHAT A PANIC DOES").
 *
 * Provider.
 *
 * Order: interrupts off; claim the panic (one CPU only); stop the other CPUs;
 * the report into the log, from "kernel: PANIC: <what happened>" to
 * "kernel: PANIC: end of report"; the saved crash report (crashrec.c); the
 * panic screen, which the add-on panic.ko draws straight into the framebuffer
 * (panicops.h), or plain text without it; a countdown on the screen; power_reboot().  Every step
 * runs once: a fault in one goes on with the next.  Nothing here uses the
 * heap, kloop, the window manager or a lock another CPU could hold. */
#include "debug.h"
#include "debug_int.h"
#include "trywd.h"
#include "klib.h"
#include "task.h"
#include "clock.h"
#include "io.h"
#include "smp.h"
#include "net.h"
#include "panicops.h"     /* the screen is the add-on panic.ko */
#include "module.h"
#include "modlive.h"      /* mod_addr_format, mod_has_code */
#include "fanguard.h"
#include "crashrec.h"     /* the report survives the restart */

/* ========================================================= the vectors */
static const char *const vec_name[32] = {
    "divide error", "debug exception", "non-maskable interrupt", "breakpoint",
    "overflow", "bound range exceeded", "invalid opcode", "device not available",
    "double fault", "coprocessor segment overrun", "invalid TSS", "segment not present",
    "stack-segment fault", "general protection fault", "page fault", "reserved exception 15",
    "x87 floating-point error", "alignment check", "machine check", "SIMD floating-point error",
    "virtualization exception", "control protection fault", "reserved exception 22",
    "reserved exception 23", "reserved exception 24", "reserved exception 25",
    "reserved exception 26", "reserved exception 27", "hypervisor injection",
    "VMM communication exception", "security exception", "reserved exception 31",
};
static const char vec_short[32][5] = {
    "#DE", "#DB", "NMI", "#BP", "#OF", "#BR", "#UD", "#NM", "#DF", "#CSO", "#TS", "#NP",
    "#SS", "#GP", "#PF", "#15", "#MF", "#AC", "#MC", "#XM", "#VE", "#CP", "#22", "#23",
    "#24", "#25", "#26", "#27", "#HV", "#VC", "#SX", "#31",
};

const char *debug_vector_name(int vec) { return vec >= 0 && vec < 32 ? vec_name[vec] : "interrupt"; }
const char *panic_vector_short(int vec) { return vec >= 0 && vec < 32 ? vec_short[vec] : "?"; }

/* one plain sentence for the screen */
static const char *vec_sentence(int vec)
{
    switch (vec) {
    case 0:  return "The kernel divided a number by zero.";
    case 1:  return "A debug trap fired inside the kernel with no debugger attached.";
    case 2:  return "The hardware reported an error the kernel cannot recover from.";
    case 3:  return "The kernel hit a breakpoint with no debugger attached.";
    case 6:  return "The kernel tried to run an instruction the processor does not know.";
    case 7:  return "The kernel used a floating-point instruction, which it never may.";
    case 8:  return "A fault happened while the processor was handling another one.";
    case 10: case 11: case 12:
             return "The processor found a broken segment or stack while running the kernel.";
    case 13: return "The kernel broke one of the processor's protection rules.";
    case 14: return "The kernel touched memory that is not there, or that it may not write.";
    case 17: return "The kernel made a misaligned memory access.";
    case 18: return "The processor reported a hardware fault (machine check).";
    case 16: case 19:
             return "A floating-point error was reported inside the kernel.";
    }
    return "The processor raised an exception the kernel cannot handle.";
}

static int has_errcode(int v)
{
    return v == 8 || v == 10 || v == 11 || v == 12 || v == 13 || v == 14 || v == 17 ||
           v == 21 || v == 29 || v == 30;
}

static void decode_err(int vec, uint64_t e, char *b, size_t cap)
{
    if (vec == 14) {
        ksnprintf(b, cap, "%s, %s, %s mode%s%s%s",
                  e & 16 ? "instruction fetch" : e & 2 ? "write" : "read",
                  e & 1 ? "page present (protection)" : "page not present",
                  e & 4 ? "user" : "kernel",
                  e & 8 ? ", reserved bit set" : "", e & 32 ? ", protection key" : "",
                  e & 64 ? ", shadow stack" : "");
    } else if (vec == 10 || vec == 11 || vec == 12 || vec == 13 || vec == 17) {
        if (!e) { strlcpy(b, "0 (no segment involved)", cap); return; }
        static const char *const tbl[4] = { "GDT", "IDT", "LDT", "IDT" };
        if ((e >> 1 & 3) == 1 || (e >> 1 & 3) == 3)
            ksnprintf(b, cap, "IDT vector %u%s", (unsigned)(e >> 3), e & 1 ? ", external" : "");
        else
            ksnprintf(b, cap, "%s selector 0x%llx%s", tbl[e >> 1 & 3], (unsigned long long)(e & ~7ull),
                      e & 1 ? ", external" : "");
    } else {
        ksnprintf(b, cap, "0x%llx", (unsigned long long)e);
    }
}

/* what the page tables say about addr: "" if mapped, else why not */
static const char *walk(uint64_t a)
{
    uint64_t cr3;
    __asm__ volatile ("mov %%cr3, %0" : "=r"(cr3));
    if ((a >> 47) != 0 && (a >> 47) != 0x1FFFF) return "not canonical";
    const uint64_t *t = (const uint64_t *)(uintptr_t)(cr3 & 0x000FFFFFFFFFF000ull);
    static const char *const lvl[4] = { "no PML4 entry", "no PDPT entry", "no page directory entry", "no page table entry" };
    for (int l = 0; l < 4; l++) {
        uint64_t e = t[(a >> (39 - 9 * l)) & 511];
        if (!(e & 1)) return lvl[l];
        if (l == 3 || (l > 0 && (e & 0x80))) return "";
        uint64_t next = e & 0x000FFFFFFFFFF000ull;
        if (next >= 0x100000000ull) return "";      /* not identity-reachable: assume mapped */
        t = (const uint64_t *)(uintptr_t)next;
    }
    return "";
}

static void decode_addr(uint64_t a, char *b, size_t cap)
{
    uint64_t lo, hi;
    uint64_t g = debug_guard_page();
    if (g && a >= g && a < g + 4096)
        ksnprintf(b, cap, "the guard page under the boot stack: the kernel stack overflowed");
    else if (a < 4096)
        ksnprintf(b, cap, "a null pointer (%s)", *walk(a) ? walk(a) : "page 0");
    else if (*walk(a))
        ksnprintf(b, cap, "not mapped (%s)", walk(a));
    else if (a >= (uint64_t)(uintptr_t)__kernel_start && a < (uint64_t)(uintptr_t)__image_end)
        ksnprintf(b, cap, "inside the kernel image");
    else if (task_stack_range(a, &lo, &hi))
        ksnprintf(b, cap, "a task's stack");
    else
        ksnprintf(b, cap, "mapped");
}

/* =========================================================== backtraces */
static int stack_of(uint64_t a, uint64_t *lo, uint64_t *hi)
{
    uint64_t sb = (uint64_t)(uintptr_t)__stack_bottom, st = (uint64_t)(uintptr_t)__stack_top;
    uint64_t ab = (uint64_t)(uintptr_t)ap_stacks, ae = (uint64_t)(uintptr_t)ap_stacks_end;
    uint64_t yb = (uint64_t)(uintptr_t)syscall_stack, ye = (uint64_t)(uintptr_t)syscall_stack_top;
    if (a >= sb && a < st) { *lo = sb; *hi = st; return 1; }
    if (a >= ab && a < ae) { *lo = ab + ((a - ab) & ~0x3FFFull); *hi = *lo + 0x4000; return 1; }
    if (a >= yb && a < ye) { *lo = yb; *hi = ye; return 1; }
    if (debug_ist_range(a, lo, hi)) return 1;
    return task_stack_range(a, lo, hi);
}

/* the kernel's own code (its constants too: harmless), or an add-on's.  By address, not by
 * the symbol table: that may be missing */
extern const char __core_ro_end[];
static int in_text(uint64_t a)
{
    return (a >= (uint64_t)(uintptr_t)__kernel_start && a < (uint64_t)(uintptr_t)__core_ro_end) || mod_has_code(a);
}

/* an address as a name, an add-on's code too ("e1000:e_rx+0x12").  The digits only
 * once naming one has faulted on this CPU (a broken module list): debug_fault_panic names
 * the fault before panic_core counts it */
static void name_of(uint64_t a, char *buf, size_t cap)
{
    static volatile uint8_t busy[SMP_MAX_CPUS];
    volatile uint8_t *b = &busy[smp_cpu_index()];
    if (*b) { ksnprintf(buf, cap, "0x%016llx", (unsigned long long)a); return; }
    *b = 1;
    mod_addr_format(a, buf, (int)cap);
    *b = 0;
}

int debug_backtrace(uint64_t rbp, uint64_t *pcs, int max)
{
    if (!rbp) rbp = (uint64_t)(uintptr_t)__builtin_frame_address(1);
    uint64_t lo, hi;
    int n = 0;
    if (!stack_of(rbp, &lo, &hi)) return 0;
    while (n < max && rbp && !(rbp & 7) && rbp >= lo && rbp + 16 <= hi) {
        const uint64_t *f = (const uint64_t *)(uintptr_t)rbp;
        uint64_t ret = f[1], next = f[0];
        if (!ret) break;
        pcs[n++] = ret;
        if (!in_text(ret)) break;
        if (next <= rbp) break;                 /* callers live higher up */
        rbp = next;
    }
    return n;
}

void debug_dump_stack(int level)
{
    uint64_t pcs[32];
    int n = debug_backtrace((uint64_t)(uintptr_t)__builtin_frame_address(0), pcs, 32);
    klog(level, "backtrace:");
    for (int i = 0; i < n; i++) {
        char s[128];
        name_of(pcs[i], s, sizeof s);
        klog(level, "  #%d %s", i, s);
    }
}

void debug_warn(const char *file, int line, const char *msg)
{
    klog(KLOG_WARN, "WARNING: %s at %s:%d", msg, file, line);
    debug_dump_stack(KLOG_WARN);
}

/* ================================================================ state */
static volatile int p_depth;
static volatile int p_stage;            /* the last step begun (go_on) */
static struct dbg_regs p_regs;
static int p_have_regs, p_vec, p_cpu, p_tid;
static char p_what[256];
static char p_task[48];
static uint64_t p_up_ms;
static char p_tail[12][160];
static int p_ntail;
static uint64_t p_pcs[32];
static int p_npcs;
static char p_sym[128], p_err[160], p_cr2[160];

static __attribute__((noreturn)) void park(void)
{
    for (;;) __asm__ volatile ("cli\n\thlt");
}

static void spin_ms(uint32_t ms)
{
    if (clock_tsc_hz()) {
        uint64_t t = clock_ms();
        while (clock_ms() - t < ms) __asm__ volatile ("pause");
    } else {
        for (uint32_t i = 0; i < ms * 1000; i++) inb(0x80);     /* ~1 us each */
    }
}

/* trywd.c restarts through it too */
__attribute__((noreturn)) void panic_hard_reboot(void);
void acpi_reset(void);
void panic_hard_reboot(void)
{
    trywd_off(0);                              /* no NMI timer into the firmware */
    acpi_reset();                              /* devhook.c */
    for (int i = 0; i < 100000; i++) inb(0x80);
    outb(0x64, 0xFE);
    for (int i = 0; i < 100000; i++) inb(0x80);
    outb(0xCF9, 0x02);
    outb(0xCF9, 0x06);
    for (int i = 0; i < 100000; i++) inb(0x80);
    static const struct { uint16_t lim; uint64_t base; } __attribute__((packed)) none = { 0, 0 };
    __asm__ volatile ("lidt %0\n\tint3" :: "m"(none));
    park();
}

static int hold_mode(void)
{
    const char *v = kcmdline_get("panic");
    return v && !strcmp(v, "hold");
}

/* How long the panic screen stays up before the reboot.  The owner's rule: 30 s, counted from the
 * panic itself, so the log flush to the PC falls inside it.  panic.reboot_s=N changes it for
 * tests; panic=hold never reboots. */
#define PANIC_REBOOT_S_DEFAULT 30

int panic_reboot_secs(void);
int panic_reboot_secs(void)
{
    long s = kcmdline_int("panic.reboot_s", PANIC_REBOOT_S_DEFAULT);
    return (int)KCLAMP(s, 0, 3600);
}

/* =========================================================== the report */
static const char *rflags_str(uint64_t f, char *b, size_t cap)
{
    static const struct { int bit; const char *n; } fl[] = {
        {0, "CF"}, {2, "PF"}, {4, "AF"}, {6, "ZF"}, {7, "SF"}, {8, "TF"}, {9, "IF"},
        {10, "DF"}, {11, "OF"}, {14, "NT"}, {16, "RF"}, {17, "VM"}, {18, "AC"}, {21, "ID"},
    };
    size_t n = 0;
    b[0] = 0;
    for (unsigned i = 0; i < sizeof fl / sizeof fl[0]; i++)
        if (f >> fl[i].bit & 1) n += (size_t)ksnprintf(b + n, cap > n ? cap - n : 0, n ? " %s" : "%s", fl[i].n);
    unsigned iopl = (unsigned)(f >> 12 & 3);
    if (iopl) ksnprintf(b + n, cap > n ? cap - n : 0, " IOPL=%u", iopl);
    return b;
}

static void report(void)
{
    char b[96];
    klog(KLOG_EMERG, "kernel: PANIC: %s", p_what);
    if (p_vec >= 0) {
        klog(KLOG_EMERG, "panic: exception %d %s (%s): %s", p_vec, vec_short[p_vec], vec_name[p_vec], vec_sentence(p_vec));
    }
    if (p_have_regs) {
        struct dbg_regs *r = &p_regs;
        klog(KLOG_EMERG, "panic: rip %016llx %s", (unsigned long long)r->rip, p_sym);
        if (p_vec >= 0 && has_errcode(p_vec))
            klog(KLOG_EMERG, "panic: error code 0x%llx: %s", (unsigned long long)r->err, p_err);
        if (p_vec == 14)
            klog(KLOG_EMERG, "panic: cr2 %016llx: %s", (unsigned long long)r->cr2, p_cr2);
        klog(KLOG_EMERG, "panic: rax %016llx rbx %016llx rcx %016llx", (unsigned long long)r->rax, (unsigned long long)r->rbx, (unsigned long long)r->rcx);
        klog(KLOG_EMERG, "panic: rdx %016llx rsi %016llx rdi %016llx", (unsigned long long)r->rdx, (unsigned long long)r->rsi, (unsigned long long)r->rdi);
        klog(KLOG_EMERG, "panic: rbp %016llx rsp %016llx r8  %016llx", (unsigned long long)r->rbp, (unsigned long long)r->rsp, (unsigned long long)r->r8);
        klog(KLOG_EMERG, "panic: r9  %016llx r10 %016llx r11 %016llx", (unsigned long long)r->r9, (unsigned long long)r->r10, (unsigned long long)r->r11);
        klog(KLOG_EMERG, "panic: r12 %016llx r13 %016llx r14 %016llx", (unsigned long long)r->r12, (unsigned long long)r->r13, (unsigned long long)r->r14);
        klog(KLOG_EMERG, "panic: r15 %016llx rflags %016llx [%s]", (unsigned long long)r->r15, (unsigned long long)r->rflags, rflags_str(r->rflags, b, sizeof b));
        uint64_t cr0, cr2, cr3, cr4;
        __asm__ volatile ("mov %%cr0, %0\n\tmov %%cr2, %1\n\tmov %%cr3, %2\n\tmov %%cr4, %3"
                          : "=r"(cr0), "=r"(cr2), "=r"(cr3), "=r"(cr4));
        if (p_vec >= 0) cr2 = r->cr2;
        klog(KLOG_EMERG, "panic: cs %04llx ss %04llx cr0 %016llx cr2 %016llx", (unsigned long long)r->cs,
             (unsigned long long)r->ss, (unsigned long long)cr0, (unsigned long long)cr2);
        klog(KLOG_EMERG, "panic: cr3 %016llx cr4 %016llx", (unsigned long long)cr3, (unsigned long long)cr4);
    } else {
        klog(KLOG_EMERG, "panic: CPU 0's registers are unknown: it did not answer the watchdog's NMI");
    }
    if (p_npcs) {
        klog(KLOG_EMERG, "panic: backtrace:");
        for (int i = 0; i < p_npcs; i++) {
            char s[128];
            name_of(p_pcs[i], s, sizeof s);
            klog(KLOG_EMERG, "panic:   #%-2d %016llx %s", i, (unsigned long long)p_pcs[i], s);
        }
    } else {
        klog(KLOG_EMERG, "panic: backtrace: none (no frame on a known stack)");
    }
    char bl[32] = "DeviOS";                       /* "DeviOS Build 101": the release file's number= (vfs_init) */
    if (debug_build_number() > 0) ksnprintf(bl, sizeof bl, "DeviOS Build %d", debug_build_number());
    klog(KLOG_EMERG, "panic: CPU %d of %d, task %s, uptime %u.%03u s, %s, build %s",
         p_cpu, smp_cpus(), p_task, (unsigned)(p_up_ms / 1000), (unsigned)(p_up_ms % 1000), bl, debug_build_id());
    klog(KLOG_EMERG, "panic: the last %d log lines before it:", p_ntail);
    for (int i = 0; i < p_ntail; i++) klog(KLOG_EMERG, "panic:   | %s", p_tail[i]);
    klog(KLOG_EMERG, "kernel: PANIC: end of report");
}

/* ============================================================ the screen */
static const struct panic_ops *ops;     /* panic.ko's, 0 without it */
static struct module *ops_mod;

static void ops_gone(struct module *m, int handover)
{
    (void)handover;
    if (m == ops_mod) { ops = 0; ops_mod = 0; }
}

int panic_ops_register(struct module *self, const struct panic_ops *o)
{
    static int hooked;
    if (!self || o->size != sizeof *o) return -EINVAL;
    if (!hooked) hooked = mod_on_gone(ops_gone) == 0;
    if (!hooked) return -ENOSPC;
    ops_mod = self;
    ops = o;
    return 0;
}

void crashrec_init(void)
{
    if (ops) mod_call(ops_mod, (const void *)(uintptr_t)ops->boot, 0, 0, 0, 0);
    else klog(KLOG_WARN, "crashrec: panic.ko is not loaded: no look for the last boot's report, this boot's goes to RAM only");
}

static const char *wait_text(char *b, size_t cap, int secs, int hold)
{
    if (hold) return "Stopped (panic=hold).";
    ksnprintf(b, cap, "Restarting in %d s.", secs);
    return b;
}

/* the plain screen: 1 shown */
static int plain_screen(void)
{
    char b[200], s[128];
    if (!textscr_begin()) return 0;
    textscr("DeviOS stopped", TEXTSCR_HEAD);
    textscr(p_what, TEXTSCR_TEXT);
    if (p_have_regs) { ksnprintf(b, sizeof b, "at %s", p_sym); textscr(b, TEXTSCR_TEXT); }
    if (p_vec == 14) { ksnprintf(b, sizeof b, "address 0x%016llx, %s", (unsigned long long)p_regs.cr2, p_cr2); textscr(b, TEXTSCR_TEXT); }
    ksnprintf(b, sizeof b, "CPU %d of %d, task %s, build %s", p_cpu, smp_cpus(), p_task, debug_build_id());
    textscr(b, TEXTSCR_TEXT);
    if (p_npcs) textscr("Backtrace", TEXTSCR_HEAD);
    for (int i = 0; i < p_npcs && i < 12; i++) {
        name_of(p_pcs[i], s, sizeof s);
        ksnprintf(b, sizeof b, "#%-2d %s", i, s);
        textscr(b, TEXTSCR_TEXT);
    }
    textscr("Last log lines", TEXTSCR_HEAD);
    for (int i = 0; i < p_ntail; i++) textscr(p_tail[i], TEXTSCR_DIM);
    return 1;
}

/* ================================================================ the steps
 * Each runs once.  A fault in one comes back here through panic_core and goes
 * on with the next, so a broken screen still ends in a restart, with the
 * report in the log and saved. */
static __attribute__((noreturn)) void go_on(void)
{
    static volatile int shown;                  /* 1 panic.ko's screen, 2 the plain one */
    char b[80];
    int hold = hold_mode();
    if (p_stage < 1) { p_stage = 1; report(); }
    if (p_stage < 2) { p_stage = 2; crashrec_panic_save(p_what); }     /* RAM and the installed drive, for the next boot */
    if (p_stage < 3) {
        p_stage = 3;
        static struct panic_info pi;
        pi.what = p_what;
        pi.vec = p_vec;
        pi.vshort = panic_vector_short(p_vec);
        pi.vname = debug_vector_name(p_vec);
        pi.sentence = vec_sentence(p_vec);
        pi.have_regs = p_have_regs;
        pi.where = p_sym;
        pi.addr = p_cr2;
        pi.err = p_err;
        pi.cr2 = p_regs.cr2;
        pi.up_ms = p_up_ms;
        pi.cpu = p_cpu;
        pi.ncpus = smp_cpus();
        pi.task = p_task;
        pi.pcs = p_pcs;
        pi.npcs = p_npcs;
        pi.tail = (const char (*)[160])p_tail;
        pi.ntail = p_ntail;
        pi.secs = panic_reboot_secs();
        pi.hold = hold;
        pi.name = name_of;
        if (ops && ops->screen(&pi)) shown = 1;
    }
    if (p_stage < 4) { p_stage = 4; if (!shown && plain_screen()) shown = 2; }
    if (p_stage < 5) p_stage = 5;
    if (p_stage > 5) shown = 0;                 /* its last line broke: no more of it */
    p_stage = 6;
    int left = panic_reboot_secs();
    if (p_up_ms && clock_tsc_hz()) {            /* the time since the panic (the report, the flush) counts */
        uint64_t used = (clock_ms() - p_up_ms) / 1000;
        left = used >= (uint64_t)left ? 0 : left - (int)used;
    }
    for (int s = hold ? 1 : left; s > 0; s--) {
        if (shown == 1) ops->bottom(s, hold);
        else if (shown) textscr_last(wait_text(b, sizeof b, s, hold));
        if (hold) {
            trywd_off(0);                       /* holding is not being stuck */
            klog(KLOG_EMERG, "panic: panic=hold: not restarting");
            park();
        }
        spin_ms(1000);
    }
    klog(KLOG_EMERG, "panic: restarting");
    power_reboot();
    panic_hard_reboot();
}

/* ============================================================ panic_core */
void panic_core(const char *what, struct dbg_regs *r, int vec, uint64_t bt_rbp)
{
    __asm__ volatile ("cli");
    fanguard_restore("panic", 1);              /* never leave the fans to a dead system */
    int me = smp_cpu_index();
    int prev = __sync_val_compare_and_swap(&debug_panic_cpu, -1, me);
    if (prev >= 0 && prev != me) park();          /* someone else is reporting */
    if (prev == me) {                             /* a fault inside the panic path */
        if (++p_depth > 6) panic_hard_reboot();
        klog_panic_mode();
        klog(KLOG_EMERG, "panic: a second fault while panicking (%s); going straight on", what);
        if (!p_what[0]) strlcpy(p_what, what, sizeof p_what);
        go_on();
    }
    klog_panic_mode();
    p_ntail = klog_tail(p_tail, 12);
    smp_halt_others();
    strlcpy(p_what, what, sizeof p_what);
    p_vec = vec;
    p_cpu = me;
    p_up_ms = clock_tsc_hz() ? clock_ms() : 0;
    if (me == 0) {
        p_tid = task_self();
        ksnprintf(p_task, sizeof p_task, "%d (%s)", p_tid, task_current_name());
    } else {
        ksnprintf(p_task, sizeof p_task, "none (CPU %d is an application processor)", me);
    }
    if (r) {
        p_regs = *r;
        p_have_regs = 1;
        name_of(r->rip, p_sym, sizeof p_sym);
        if (vec >= 0 && has_errcode(vec)) decode_err(vec, r->err, p_err, sizeof p_err);
        if (vec == 14) decode_addr(r->cr2, p_cr2, sizeof p_cr2);
        p_npcs = 0;
        if (vec >= 0 || vec == -3) p_pcs[p_npcs++] = r->rip;
        p_npcs += debug_backtrace(bt_rbp, p_pcs + p_npcs, 32 - p_npcs);
    }
    go_on();
}

/* ============================================================ the entries */
/* store the registers as they are at the call (rip = the return address) */
__asm__(
    ".text\n"
    ".globl panic_capture_regs\n"
    "panic_capture_regs:\n"
    "    mov %rax, 120(%rdi)\n"
    "    mov %rbx, 112(%rdi)\n"
    "    mov %rcx, 104(%rdi)\n"
    "    mov %rdx, 96(%rdi)\n"
    "    mov %rsi, 88(%rdi)\n"
    "    mov %rdi, 80(%rdi)\n"
    "    mov %rbp, 72(%rdi)\n"
    "    mov %r8, 64(%rdi)\n"
    "    mov %r9, 56(%rdi)\n"
    "    mov %r10, 48(%rdi)\n"
    "    mov %r11, 40(%rdi)\n"
    "    mov %r12, 32(%rdi)\n"
    "    mov %r13, 24(%rdi)\n"
    "    mov %r14, 16(%rdi)\n"
    "    mov %r15, 8(%rdi)\n"
    "    mov %cr2, %rax\n"
    "    mov %rax, 0(%rdi)\n"
    "    movq $-1, 128(%rdi)\n"
    "    movq $0, 136(%rdi)\n"
    "    mov (%rsp), %rax\n"
    "    mov %rax, 144(%rdi)\n"
    "    xor %eax, %eax\n"
    "    mov %cs, %ax\n"
    "    mov %rax, 152(%rdi)\n"
    "    pushfq\n"
    "    pop %rax\n"
    "    mov %rax, 160(%rdi)\n"
    "    lea 8(%rsp), %rax\n"
    "    mov %rax, 168(%rdi)\n"
    "    xor %eax, %eax\n"
    "    mov %ss, %ax\n"
    "    mov %rax, 176(%rdi)\n"
    "    mov 120(%rdi), %rax\n"
    "    ret\n");

static struct dbg_regs call_regs;

void panic(const char *fmt, ...)
{
    __asm__ volatile ("cli");
    if (debug_panic_cpu < 0) panic_capture_regs(&call_regs);
    call_regs.rip = (uint64_t)(uintptr_t)__builtin_return_address(0);
    char what[256];
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    kvsnprintf(what, sizeof what, fmt, ap);
    __builtin_va_end(ap);
    panic_core(what, &call_regs, -1, (uint64_t)(uintptr_t)__builtin_frame_address(0));
}

void panic_assert(const char *expr, const char *file, int line, const char *func)
{
    __asm__ volatile ("cli");
    if (debug_panic_cpu < 0) panic_capture_regs(&call_regs);
    call_regs.rip = (uint64_t)(uintptr_t)__builtin_return_address(0);
    char what[256];
    ksnprintf(what, sizeof what, "assertion failed: %s at %s:%d in %s()", expr, file, line, func);
    panic_core(what, &call_regs, -1, (uint64_t)(uintptr_t)__builtin_frame_address(0));
}

void debug_fault_panic(struct dbg_regs *r)
{
    char what[256], sym[128];
    int v = (int)r->vec;
    name_of(r->rip, sym, sizeof sym);
    uint64_t g = debug_guard_page();
    int overflow = g && ((r->rsp >= g - 64 && r->rsp < g + 4096 + 256) ||
                         (v == 14 && r->cr2 >= g && r->cr2 < g + 4096));
    if (v == 14 && !overflow)
        ksnprintf(what, sizeof what, "page fault at %s: %s %s address 0x%016llx", sym,
                  r->err & 16 ? "instruction fetch from" : r->err & 2 ? "write to" : "read of",
                  r->err & 1 ? "a protected" : "an unmapped", (unsigned long long)r->cr2);
    else if (overflow)
        ksnprintf(what, sizeof what, "%s at %s: the kernel stack overflowed into its guard page", vec_name[v & 31], sym);
    else
        ksnprintf(what, sizeof what, "%s at %s", vec_name[v & 31], sym);
    panic_core(what, r, v & 31, r->rbp);
}

void panic_from_watchdog_cpu(uint64_t stall_ms)
{
    char what[160];
    ksnprintf(what, sizeof what, "watchdog: CPU 0 stopped responding for %u ms (it did not answer the NMI)",
              (unsigned)stall_ms);
    panic_core(what, 0, -2, 0);
}
