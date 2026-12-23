/* The sensors module may take the fans from the BIOS (Dell SMM: set fan
 * levels, and on models where the BIOS keeps taking them back, the "disable
 * BIOS fan control" call).  While it does, it calls fanguard_beat every 2 s
 * with the SMM call that gives control back (0: none needed) and its fans.
 * The core then gives the fans back to the BIOS by itself:
 *   - when a shutdown or restart starts (power_request), and in power_off /
 *     power_reboot for the other paths (core swap, boot slots, self-build);
 *   - on a panic (panic_core), before anything else;
 *   - when the beat stops for 10 s (the module crashed, hung or went away
 *     without doing it): mod_kloop calls fanguard_tick.
 * "Back" is the restore call when there is one, else every fan at its
 * highest level until the BIOS takes them (it does on its next pass).
 * fanguard_beat(0, 0): the module gave them back itself; nothing armed.
 * Log: "fans: back to the BIOS (<why>)".
 *
 * the thermal failsafe lives here too (it was powerd.c's): on
 * every sample the sensors module takes (thermal_sample), Tctl >=
 * sensors.crit= (95 C) slows every CPU to its slowest P-state with boost off
 * and the sensors module runs the fans at max, released below crit - 10;
 * >= sensors.poweroff= (105 C) on two samples in a row powers off cleanly
 * (power_request).  sensors.fake_temp=N (tests) feeds N every 2 s instead,
 * and lets "faketemp N" on /dev/dvpower change it (thermal_fake).  It needs
 * no daemon: dv-power's policy and its kernel relay (powerd.c) can go. */
#include <stdint.h>
#include <stddef.h>
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "io.h"
#include "smp.h"
#include "task.h"
#include "net.h"
#include "fanguard.h"
#include "powerd.h"

static volatile uint32_t fg_cmd, fg_mask;
static volatile int fg_armed;
static volatile uint64_t fg_beat_ms;

static void fg_smm(uint32_t cmd, uint32_t arg)
{
    uint32_t a = cmd, b = arg, c = 0, d = 0, s = 0, di = 0;
    __asm__ volatile ("outb %%al, $0xb2\n\toutb %%al, $0x84"
                      : "+a"(a), "+b"(b), "+c"(c), "+d"(d), "+S"(s), "+D"(di) :: "memory");
}

void fanguard_beat(uint32_t restore_cmd, uint32_t fan_mask)
{
    if (!restore_cmd && !fan_mask) { fg_armed = 0; return; }
    fg_cmd = restore_cmd;
    fg_mask = fan_mask;
    fg_beat_ms = clock_ms();
    fg_armed = 1;
}

/* late: a panic or the last moment before the power goes (no klog, the serial line only) */
void fanguard_restore(const char *why, int late)
{
    if (!fg_armed) return;
    fg_armed = 0;
    if (fg_cmd) fg_smm(fg_cmd, 0);
    else
        for (uint32_t f = 0; f < 8; f++)
            if (fg_mask & (1u << f)) fg_smm(0x01A3, f | 2u << 8);
    if (late) { dbg_print("fans: back to the BIOS ("); dbg_print(why); dbg_print(")\n"); }
    else klog(KLOG_NOTICE, "fans: back to the BIOS (%s)", why);
}

/* ------------------------------------------------------------ the thermal failsafe */
/* the thermal failsafe */
static int th_init, th_zen, th_slow, th_fw_cpb, th_on, th_hits, th_mc = -1, th_going, th_crit, th_off;
static int th_fake = -1, th_fake_on;
static volatile int th_pending;            /* asked off CPU 0: the poller applies it */
static uint64_t th_next;

static uint64_t rdmsr(uint32_t m)
{
    uint32_t lo, hi;
    __asm__ volatile ("rdmsr" : "=a"(lo), "=d"(hi) : "c"(m));
    return (uint64_t)hi << 32 | lo;
}
static void wrmsr(uint32_t m, uint64_t v)
{
    __asm__ volatile ("wrmsr" : : "c"(m), "a"((uint32_t)v), "d"((uint32_t)(v >> 32)));
}
static void cpuid4(uint32_t leaf, uint32_t r[4])
{
    uint32_t a = leaf, b = 0, c = 0, d = 0;
    __asm__ volatile ("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
    r[0] = a; r[1] = b; r[2] = c; r[3] = d;
}

/* Zen's P-state MSRs (as the powerplan module): PStateCurLim C001_0061 6:4 the slowest,
 * PStateCtl C001_0062 2:0, HWCR C001_0015 bit 25 boost off */
static void th_probe(void)
{
    uint32_t r[4];
    th_init = 1;
    th_crit = (int)kcmdline_int("sensors.crit", 95) * 1000;
    th_off = (int)kcmdline_int("sensors.poweroff", 105) * 1000;
    if (kcmdline_get("sensors.fake_temp")) {
        th_fake_on = 1;
        th_fake = (int)kcmdline_int("sensors.fake_temp", -1);
    }
    cpuid4(0, r);
    if (r[1] != 0x68747541) return;                               /* "AuthenticAMD" */
    cpuid4(1, r);
    int fam = (int)(r[0] >> 8 & 15);
    if (fam == 15) fam += (int)(r[0] >> 20 & 255);
    cpuid4(0x80000000u, r);
    if ((fam != 0x17 && fam != 0x19 && fam != 0x1A) || r[0] < 0x80000007u) return;
    cpuid4(0x80000007u, r);
    if (!(r[3] >> 7 & 1)) return;
    th_zen = 1;
    th_slow = (int)(rdmsr(0xC0010061u) >> 4 & 7);
    th_fw_cpb = (int)(rdmsr(0xC0010015u) >> 25 & 1);
}

static void th_cpu(int part, int parts, void *arg)
{
    (void)part; (void)parts; (void)arg;
    uint64_t p = th_on ? (uint64_t)th_slow : 0, v = rdmsr(0xC0010062u);
    if ((v & 7) != p) wrmsr(0xC0010062u, (v & ~7ull) | p);
    uint64_t h = rdmsr(0xC0010015u), w = th_on || th_fw_cpb ? h | (1ull << 25) : h & ~(1ull << 25);
    if (w != h) wrmsr(0xC0010015u, w);
}

static void th_apply(void)
{
    if (!th_zen) return;
    if (smp_cpu_index() != 0) { th_pending = 1; return; }
    th_pending = 0;
    smp_run(th_cpu, 0);
}

static int th_feed(int mc)
{
    if (!th_init) th_probe();
    th_mc = mc;
    if (mc < -20000) return th_on;
    if (!th_on && mc >= th_crit) {
        th_on = 1;
        klog(KLOG_CRIT, "thermal: throttle on at %d C (fans max, %s)", mc / 1000,
             th_zen ? "every CPU at its slowest P-state, no boost" : "no P-states here to slow");
        th_apply();
    } else if (th_on && mc < th_crit - 10000) {
        th_on = 0;
        klog(KLOG_WARN, "thermal: throttle off at %d C", mc / 1000);
        th_apply();
    } else if (th_on) th_apply();                                /* again: nobody undoes it */
    if (mc >= th_off) {
        if (++th_hits >= 2 && !th_going) {
            th_going = 1;
            klog(KLOG_EMERG, "thermal: power off at %d C", mc / 1000);
            power_request(0);
        }
    } else th_hits = 0;
    return th_on;
}

int thermal_sample(int mc)
{
    if (!th_init) th_probe();
    if (th_fake_on) return th_on;          /* a test feeds its own figure (pd_poll) */
    return th_feed(mc);
}

int thermal_throttled(void) { return th_on; }

int thermal_last_mc(void) { return th_mc; }

int thermal_fake(int c)
{
    if (!th_init) th_probe();
    if (!th_fake_on) return -EPERM;
    th_fake = c;
    th_next = 0;
    klog(KLOG_INFO, "thermal: test temperature %d C", th_fake);
    return 0;
}

static void th_tick(void)
{
    static int said;
    if (!th_init) th_probe();
    if (th_fake_on && !said) { said = 1; klog(KLOG_INFO, "thermal: test temperature %d C (sensors.fake_temp)", th_fake); }
    if (th_pending && smp_cpu_index() == 0) th_apply();
    uint64_t now = clock_ms();
    if (th_fake_on && now >= th_next) {    /* the test's temperature, every 2 s like the sensors module */
        th_next = now + 2000;
        if (th_fake >= 0) th_feed(th_fake * 1000);
    }
}

void fanguard_tick(void)
{
    static int pd;                         /* powerd starts here, so a live patch starts it too */
    if (!pd) { pd = 1; powerd_init(); }
    th_tick();
    if (fg_armed && clock_ms() - fg_beat_ms > 10000) fanguard_restore("the sensors module stopped its watch", 0);
}
