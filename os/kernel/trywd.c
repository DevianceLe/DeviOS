/* trywd.c -- a new core's one try that hangs before the desktop
 * is up restarts the machine by itself, and stage 2 then loads the confirmed
 * core (bootslot.h).  Before this, only the power button did that: the
 * watchdog in debug.c judges CPU 0's heartbeat from the desktop on.
 *
 * ONE DEADLINE: the desktop is up TRYWD_S seconds after the start, or the
 * core is given up.  It covers a CPU stuck with interrupts off and a kernel
 * that runs on without ever showing the desktop.  Two watchers, independent
 * of each other, look at it:
 *   1. an NMI on CPU 0 from an HPET timer through the IOAPIC (the kernel uses
 *      neither otherwise), every 250 ms, from the first lines of kern_main.
 *      NMIs arrive with interrupts off.  Its ticks are the clock, so it needs
 *      no calibration.  Every table and register is checked first; anything
 *      unexpected and this watcher stays off, with the reason in the log.
 *   2. the watchdog's CPU (debug.c wd_main), from smp_init on.  It also sees
 *      a CPU 0 that takes no NMI (a bus access that never ends).
 * On firing: a panic with CPU 0's registers where it hung, so the report is
 * kept for the next boot (crashrec.c), then the restart.  If the panic path
 * hangs as well, the NMI (or a parked CPU) restarts the machine PARK_S later.
 * Before trywd_log_ready the panic path cannot run: a short report in RAM
 * (none before mem_init), then the restart.
 *
 * ONLY ON A TRY: slot_boot == BOOTSLOT_BOOT_TRY as stage 2 left it, not after
 * a core swap (that has its own watchdog).  Any other start touches no HPET
 * or IOAPIC register, and nothing can be left over from an earlier try: the
 * HPET and the IOAPIC only make NMIs, the CPU restarts the machine.
 * NOT COVERED: stage 2, and _start in pm.asm before kern_main.
 * AT ONCE: a try without a root file system (vfs_init: its disk's driver
 * failed, or XFS did) can only end at the rescue screen, with nobody there: trywd_failed.
 * Markers: "trywd: ..."; the report says "watchdog: the new core in slot B
 * did not bring the desktop up in 90 s ...". */
#include <stdint.h>
#include "trywd.h"
#include "debug_int.h"
#include "bootinfo.h"
#include "bootslot.h"
#include "handover.h"
#include "crashrec.h"
#include "modlive.h"      /* mod_addr_format, an add-on's code by name */
#include "klib.h"
#include "clock.h"
#include "smp.h"
#include "task.h"
#include "io.h"

#define TICK_MS     250u
#define FIRST_MS    10u
#define PARK_S      15u                 /* on top of the panic screen's own seconds */
#define FOREIGN_MAX 200u                /* NMIs on our pin that are not ours: more is a storm */

extern uint64_t ho_entry_rsi;           /* pm.asm */
extern uint64_t idt_table[];
extern uint64_t fault_stub_addrs[];
void trywd_stub(void);                  /* pm.asm: the NMI gate until trywd_log_ready */
const volatile uint8_t *smp_acpi_table(const char *sig);                        /* smp.c */
__attribute__((noreturn)) void panic_hard_reboot(void);                          /* panic.c */
int  panic_reboot_secs(void);

static volatile int on;                 /* the watch is on (a try, the desktop not up yet) */
static volatile int stage;              /* 0 start, 1 memory and the RAM report, 2 the log and the panic path */
static volatile int fired;              /* CPU 0 is giving the core up */
static volatile int ap_asked;           /* the other CPU sent CPU 0 an NMI: the time is up */
static uint32_t limit_ms = TRYWD_S * 1000u;
static volatile uint32_t up_ms;         /* NMI time since the start */
static volatile uint32_t ticks, foreign, panic_ms;

/* ------------------------------------------------------- the NMI's timer */
static volatile uint32_t *hpet, *ioapic;
static int tmr, pin, hpet_started;
static volatile int nmi_on, nmi_tail;
static uint32_t per_ms, next, step_ms;  /* HPET counts per ms, the comparator, what this tick is worth */
static uint32_t routes;                 /* the IOAPIC pins the timers can use (for the log) */
static const char *no_nmi = "not set up";

#define H(off)   hpet[(off) / 4]
#define T_CFG    (0x100u + 0x20u * (uint32_t)tmr)
#define T_CMP    (T_CFG + 8)

static uint32_t io_rd(uint32_t reg) { ioapic[0] = reg; return ioapic[4]; }
static void io_wr(uint32_t reg, uint32_t v) { ioapic[0] = reg; ioapic[4] = v; }

static uint32_t t32(const volatile uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* a register page where mem.c maps it uncached */
static int mmio_ok(uint32_t a) { return a >= 0xFEC00000u && a < 0xFFFFF000u && !(a & 0xF); }

static void arm(uint32_t ms)
{
    step_ms = ms;
    next = H(0xF0) + ms * per_ms;
    H(T_CMP) = next;
}

/* 0, or why this machine gets no NMI timer (nothing was changed then) */
static const char *nmi_setup(void)
{
    const volatile uint8_t *t = smp_acpi_table("HPET"), *m = smp_acpi_table("APIC");
    if (!t || !m) return "no HPET or MADT table";
    if (t32(t + 4) < 56 || t[40] != 0 || t32(t + 48) || !mmio_ok(t32(t + 44))) return "an unexpected HPET table";
    uint32_t io = 0, len = t32(m + 4);
    for (uint32_t o = 44; o + 2 <= len && m[o + 1] >= 2; o += m[o + 1])
        if (m[o] == 1 && m[o + 1] >= 12 && t32(m + o + 8) == 0) io = t32(m + o + 4);
    if (!mmio_ok(io)) return "no IOAPIC for interrupts 0-23";
    hpet = (volatile uint32_t *)(uintptr_t)t32(t + 44);
    ioapic = (volatile uint32_t *)(uintptr_t)io;

    uint32_t cap = H(0), fs = H(4), ver = io_rd(1);
    if (!(cap & 0xFF) || cap == 0xFFFFFFFFu || fs < 1000000u || fs > 100000000u) return "the HPET does not answer";
    if (ver == 0xFFFFFFFFu || !(ver & 0xFF) || (ver >> 16 & 0xFF) < 23) return "the IOAPIC does not answer";
    per_ms = (uint32_t)(1000000000000ull / fs);
    int n = (int)(cap >> 8 & 31) + 1, found = 0;
    for (tmr = n - 1; tmr >= ((H(0x10) & 2) ? 2 : 0) && !found; tmr--) {
        uint32_t c = H(T_CFG), route = H(T_CFG + 4);
        routes |= route;
        if (c & (1u << 2 | 1u << 14)) continue;                     /* somebody uses it */
        for (pin = 23; pin >= 16; pin--)                            /* 0-15 are the old ISA lines */
            if ((route >> pin & 1) && (io_rd(0x10 + 2 * (uint32_t)pin) & 1u << 16)) { found = 1; break; }
        if (found) break;
    }
    if (!found) return "no free HPET timer with a free IOAPIC pin";
    if (!(H(0x10) & 1)) { H(0x10) |= 1; hpet_started = 1; }
    uint32_t c0 = H(0xF0);
    int i = 0;
    while (i < 100000 && H(0xF0) == c0) i++;
    uint32_t cfg = (H(T_CFG) & ~(1u << 1 | 1u << 3 | 31u << 9)) | 1u << 8 | (uint32_t)pin << 9;   /* edge, once, 32 bits */
    if (i < 100000) H(T_CFG) = cfg;
    if (i == 100000 || (H(T_CFG) >> 9 & 31) != (uint32_t)pin) {
        if (hpet_started) H(0x10) &= ~1u;
        return i == 100000 ? "the HPET does not count" : "the HPET timer does not take its pin";
    }
    uint32_t a, b, c, d;
    __asm__ volatile ("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
    io_wr(0x11 + 2 * (uint32_t)pin, b & 0xFF000000u);               /* to this CPU's APIC id */
    io_wr(0x10 + 2 * (uint32_t)pin, 0x400u);                        /* NMI, edge, unmasked */
    nmi_on = 1;
    arm(FIRST_MS);
    H(T_CFG) = cfg | 1u << 2;
    arm(FIRST_MS);
    return 0;
}

static void nmi_stop(void)
{
    if (!nmi_on) return;
    nmi_on = 0;
    nmi_tail = 1;                       /* one may be on its way */
    io_wr(0x10 + 2 * (uint32_t)pin, 1u << 16);
    H(T_CFG) &= ~(1u << 2);
    if (hpet_started) H(0x10) &= ~1u;
}

/* --------------------------------------------------------- giving it up */
static uint8_t fire_stack[16384] __attribute__((aligned(16)));
static struct dbg_regs fire_regs;
static char fire_what[200];

static void what_line(const char *where)
{
    const volatile struct bootinfo *bi = (const volatile struct bootinfo *)(uintptr_t)BOOTINFO_ADDR;
    ksnprintf(fire_what, sizeof fire_what, "watchdog: " TRYWD_WHAT " %c did not bring the desktop up in %u s, "
              "it is given up; CPU 0 %s", bi->slot ? 'B' : 'A', limit_ms / 1000, where);
}

void trywd_fire_panic(void);
void trywd_go(void *stack_top);          /* pm.asm: open NMIs, trywd_fire_panic there */
__attribute__((used)) void trywd_fire_panic(void)
{
    panic_core(fire_what, &fire_regs, -3, fire_regs.rbp);
}

/* CPU 0, in the NMI: rip and flags are where it was */
static void fire(struct dbg_regs *r, uint64_t rip, uint64_t flags)
{
    char sym[80], w[120];
    fired = 1;
    mod_addr_format(rip, sym, sizeof sym);
    ksnprintf(w, sizeof w, "was in %s%s", sym, flags & 0x200 ? "" : ", interrupts off");
    what_line(w);
    if (stage < 2 || !r) {
        dbg_print("trywd: ");
        dbg_print(fire_what);
        dbg_print("; restarting\n");
        nmi_stop();
        if (stage) crashrec_panic_save(fire_what);
        panic_hard_reboot();
    }
    /* on a stack of its own with NMIs open again: the next ticks watch the panic path */
    fire_regs = *r;
    trywd_go(fire_stack + sizeof fire_stack);
    __builtin_unreachable();
}

/* one NMI on CPU 0: 1 if it was ours */
static int tick(struct dbg_regs *r, uint64_t rip, uint64_t flags)
{
    if (ap_asked && on && !fired && debug_panic_cpu < 0) fire(r, rip, flags);
    if (!nmi_on) {
        int t = nmi_tail;
        nmi_tail = 0;
        return t && !debug_wd_fired;            /* never the watchdog's NMI */
    }
    if ((int32_t)(H(0xF0) - next) < 0) {        /* another device on the pin: time does not move */
        if (++foreign == FOREIGN_MAX) {
            nmi_stop();
            dbg_print("trywd: too many foreign NMIs, the NMI timer is off\n");
        }
        return 1;
    }
    up_ms += step_ms;
    ticks++;
    arm(TICK_MS);
    if (debug_panic_cpu >= 0) {                 /* a panic, ours or another: it must end in a restart */
        panic_ms += TICK_MS;
        if (panic_ms >= ((uint32_t)panic_reboot_secs() + PARK_S) * 1000u) {
            nmi_stop();
            dbg_print("trywd: the panic path is stuck, restarting\n");
            panic_hard_reboot();
        }
    } else if (on && !fired && up_ms >= limit_ms) fire(r, rip, flags);
    return 1;
}

int trywd_nmi(struct dbg_regs *r) { return tick(r, r->rip, r->rflags); }

/* pm.asm trywd_stub: f = rip, cs, rflags */
void trywd_early_nmi(uint64_t *f);
void trywd_early_nmi(uint64_t *f) { tick(0, f[0], f[2]); }

/* the watchdog's CPU: it comes a little later than the NMI timer */
void trywd_ap_check(void)
{
    if (!on || fired || ap_asked || clock_ms() < limit_ms + 1500u) return;
    ap_asked = 1;
    klog(KLOG_ERR, "trywd: CPU %d: the desktop is not up after %u s, sending CPU 0 an NMI", smp_cpu_index(),
         limit_ms / 1000);
    smp_send_nmi(0);
    uint64_t t = clock_ms();
    while (clock_ms() - t < 2000 && debug_panic_cpu < 0 && on) __asm__ volatile ("pause");
    if (debug_panic_cpu >= 0 || !on) return;
    what_line("did not answer an NMI");
    panic_core(fire_what, 0, -2, 0);
}

void trywd_park(int cpu)
{
    if (!on || (cpu && cpu != debug_watchdog_cpu())) return;
    uint64_t t = clock_ms(), ms = ((uint64_t)panic_reboot_secs() + PARK_S + 2) * 1000u;
    while (clock_ms() - t < ms) {
        if (!on) return;                        /* the panic path restarts, or holds */
        __asm__ volatile ("pause");
    }
    panic_hard_reboot();
}

/* --------------------------------------------------------- on and off */
void trywd_start(void)
{
    const volatile struct bootinfo *bi = (const volatile struct bootinfo *)(uintptr_t)BOOTINFO_ADDR;
    if (bi->magic != BOOTINFO_MAGIC || !(bi->flags & BI_SLOT) || !(bi->flags & BI_DISKBOOT) || bi->slot > 1 ||
        bi->slot_boot != BOOTSLOT_BOOT_TRY || (uint32_t)ho_entry_rsi == HO_ENTRY_MAGIC)
        return;
    /* the gate for the time before the kernel's page tables and IST stacks (one 8-byte store) */
    uint64_t a = (uint64_t)(uintptr_t)trywd_stub;
    idt_table[2 * 2] = (idt_table[2 * 2] & 0x0000FFFFFFFF0000ull) | (a & 0xFFFF) | (a >> 16 & 0xFFFF) << 48;
    on = 1;
    no_nmi = nmi_setup();
}

void trywd_mem_ready(void) { if (on) stage = 1; }

void trywd_log_ready(void)
{
    if (!on) return;
    uint64_t a = fault_stub_addrs[2];
    idt_table[2 * 2] = (idt_table[2 * 2] & 0x0000FFFFFFFF0000ull) | (a & 0xFFFF) | (a >> 16 & 0xFFFF) << 48;
    long s = kcmdline_int("trywd.s", TRYWD_S);
    if (s <= 0) { trywd_off("trywd.s=0"); return; }
    limit_ms = (uint32_t)KCLAMP(s, 5, 3600) * 1000u;
    stage = 2;
    if (nmi_on && !ticks) {                     /* clock_init alone takes 60 ms: the first was due after 10 */
        nmi_stop();
        no_nmi = "its interrupts do not arrive";
    }
    klog(KLOG_NOTICE, "trywd: this core is on its one try: without a desktop %u s after the start it is given up",
         limit_ms / 1000);
    if (nmi_on) klog(KLOG_INFO, "trywd: the NMI timer runs (HPET timer %d, IOAPIC pin %d, %u ticks so far)", tmr, pin, ticks);
    else klog(KLOG_WARN, "trywd: no NMI timer (%s; HPET pins 0x%x): only another CPU watches, once the CPUs are up",
              no_nmi, routes);
}

void trywd_smp_ready(void)
{
    if (!on) return;
    int cpu = debug_watchdog_early();
    if (cpu > 0) klog(KLOG_INFO, "trywd: CPU %d watches too", cpu);
    else klog(KLOG_WARN, "trywd: no other CPU to watch%s", nmi_on ? "" : ": a hang needs the power button");
}

/* this start cannot get any further: on a try, the version before it is the way out */
void trywd_failed(const char *why)
{
    if (on && stage == 2 && !fired)
        panic("a new version's first start failed: %s. The version before it starts again", why);
}

void trywd_off(const char *why)
{
    if (!on) return;
    on = 0;
    nmi_stop();
    if (why) klog(KLOG_NOTICE, "trywd: over: %s (%u ms after the start, %u NMI ticks, %u foreign)", why,
                  (unsigned)clock_ms(), ticks, foreign);
}
int trywd_watching(void) { return on; }
