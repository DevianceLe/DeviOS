/* powerplan.c -- the module "powerplan" (the CPU speed driver only): AMD's P-state MSRs per CPU,
 * as Linux's acpi-cpufreq does on Zen but read from the CPU itself instead of
 * ACPI's _PSS:
 *   PStateDef C001_0064+n (bit 63 enabled, CpuFid 7:0, CpuDfsId 13:8,
 *   MHz = 200 * Fid / DfsId), PStateCurLim C001_0061 (6:4 the slowest
 *   P-state), PStateCtl C001_0062 (2:0 the P-state asked for) and
 *   HWCR C001_0015 bit 25 (boost off).
 * Only Zen parts (families 17h, 19h, 1Ah) with CPUID's HwPstate bit; nothing
 * else is ever written, so the firmware's limits stay in charge.  CPPC (Zen 2
 * and later, what amd-pstate uses) is only reported: Raven has none.
 * Each CPU's load is MPERF / TSC (the time it was awake) and its clock
 * APERF / MPERF times the TSC's rate, sampled every second.
 *
 * The plans and the choice of P-state are the power daemon dv-power's
 * (user/power/): it reads /proc/cpupstate and writes what each CPU should
 * ask for.  When it says nothing for 10 s (it died or hangs), the CPUs go
 * back to the firmware's default (P0, the firmware's boost).  While the
 * core's thermal failsafe throttles (thermal_throttled, powerd.c) this
 * module writes nothing.
 *
 * /proc/cpupstate, read:
 *   pstates <n> <MHz of P0> ... <MHz of the slowest>   (n 0: no P-state control)
 *   boost <0|1 can> <0|1 the firmware has it off> cppc <0|1> eff <0|1 APERF/MPERF> threads <n> tsc <MHz>
 *   cpu <n> <load per mille> <MHz> <P-state now> <P-state asked>   (each CPU sampled)
 * write (lines): "req all <P>", "req <cpu> <P>", "boost 0|1", "default".
 * /proc/cpumhz (only with APERF/MPERF): line 1 the average of every CPU's
 * clock in MHz, line 2 each CPU's ("-" = not reached); empty until the
 * first sample.  The desktop's corner shows line 1 as "CPU 2.9 GHz".
 * It binds the chipset's ISA/LPC bridge (class 06/01) so the autoloader
 * loads it on every PC.  Log: "powerplan: cpu ...", "powerplan: CPUs back
 * to the firmware's default (...)". */
#include "module.h"
#include "klib.h"
#include "debug.h"
#include "vfs.h"
#include "clock.h"
#include "smp.h"

#define MSR_MPERF       0xE7u
#define MSR_APERF       0xE8u
#define MSR_HWCR        0xC0010015u
#define HWCR_CPB_DIS    (1ull << 25)
#define MSR_PST_LIMIT   0xC0010061u
#define MSR_PST_CTL     0xC0010062u
#define MSR_PST_STAT    0xC0010063u
#define MSR_PST_DEF0    0xC0010064u
#define NCPU            SMP_MAX_CPUS
#define LEASE_MS        10000

static const struct pci_dev *bound;
static int has_pst, has_cpb, cpb_cpuid, fw_cpb_dis, has_eff, has_cppc, npst, pst_mhz[8], ref_mhz, nthreads;
static char cpu_what[48];
static volatile int boost_on = 1, driven;    /* driven: the daemon's requests apply (else P0, the firmware's boost) */
static int cpu_req[NCPU], cpu_seen[NCPU], cpu_load[NCPU], cpu_mhz[NCPU], cpu_pst[NCPU];
static uint64_t cpu_t[NCPU], cpu_a[NCPU], cpu_m[NCPU];
static uint64_t next_ms, last_word;

/* ------------------------------------------------------------ the CPU */
static void cpuid4(uint32_t leaf, uint32_t r[4])
{
    uint32_t a = leaf, b = 0, c = 0, d = 0;
    __asm__ volatile ("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
    r[0] = a; r[1] = b; r[2] = c; r[3] = d;
}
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

static void cpu_probe(void)
{
    uint32_t r[4];
    cpuid4(0, r);
    uint32_t maxl = r[0];
    int amd = r[1] == 0x68747541;                             /* "AuthenticAMD" */
    if (maxl >= 6) { cpuid4(6, r); has_eff = (int)(r[2] & 1); }   /* APERF/MPERF */
    cpuid4(1, r);
    int fam = (int)(r[0] >> 8 & 15);
    if (fam == 15) fam += (int)(r[0] >> 20 & 255);
    cpuid4(0x80000000u, r);
    uint32_t maxe = r[0];
    if (amd && (fam == 0x17 || fam == 0x19 || fam == 0x1A) && maxe >= 0x80000007u) {
        cpuid4(0x80000007u, r);
        has_pst = (int)(r[3] >> 7 & 1);
        cpb_cpuid = (int)(r[3] >> 9 & 1);
        if (maxe >= 0x80000008u) {
            cpuid4(0x80000008u, r);
            has_cppc = (int)(r[1] >> 27 & 1);
            nthreads = (int)(r[2] & 0xFF) + 1;
        }
    }
    if (has_pst) {
        int last = (int)(rdmsr(MSR_PST_LIMIT) >> 4 & 7);
        for (int i = 0; i <= last; i++) {
            uint64_t d = rdmsr(MSR_PST_DEF0 + (uint32_t)i);
            int fid = (int)(d & 0xFF), did = (int)(d >> 8 & 0x3F);
            if (!(d >> 63) || !did) break;
            pst_mhz[i] = 200 * fid / did;
            npst = i + 1;
        }
        if (npst < 1) has_pst = 0;
    }
    /* HWCR's boost bit is there on every Zen part, even where CPUID's CPB
     * bit is clear (the test laptop's 2500U: clear, yet it boosts to ~2.9 GHz) */
    if (has_pst) {
        has_cpb = 1;
        fw_cpb_dis = (int)(rdmsr(MSR_HWCR) >> 25 & 1);
    }
    ref_mhz = (int)(clock_tsc_hz() / 1000000);
    int n = 0;
    cpu_what[0] = 0;
    if (has_pst)
        for (int i = 0; i < npst; i++)
            n += ksnprintf(cpu_what + n, sizeof cpu_what - (size_t)n, "%s%d", i ? "/" : "", pst_mhz[i]);
    klog(KLOG_INFO, "powerplan: cpu family %xh, %d threads, P-states %s%s, boost %s (CPUID %d, firmware %s), "
         "CPPC %s, APERF/MPERF %s, TSC %d MHz", fam, nthreads, has_pst ? cpu_what : "none", has_pst ? " MHz" : "",
         has_cpb ? "yes" : "no", cpb_cpuid, fw_cpb_dis ? "off" : "on", has_cppc ? "yes" : "no", has_eff ? "yes" : "no",
         ref_mhz);
}

/* the core's thermal failsafe holds the CPUs (powerd.c): hands off */
static int throttled(void)
{
    typedef int (*th_fn)(void);
    th_fn f = (th_fn)(uintptr_t)mod_symbol("thermal_throttled");
    return f && f();
}

/* on every CPU (smp_run): read its counters, then ask for the P-state the daemon chose */
static void on_cpu(int part, int parts, void *arg)
{
    (void)part; (void)parts;
    int hands_off = arg != 0;
    int c = smp_cpu_index();
    if (c < 0 || c >= NCPU) return;
    if (has_eff) {
        uint64_t t = clock_tsc(), a = rdmsr(MSR_APERF), m = rdmsr(MSR_MPERF);
        if (cpu_seen[c]) {
            uint64_t dt = t - cpu_t[c], da = a - cpu_a[c], dm = m - cpu_m[c];
            cpu_load[c] = dt ? (int)(dm * 1000 / dt) : 0;
            cpu_mhz[c] = dm ? (int)(da * (uint64_t)ref_mhz / dm) : 0;
        }
        cpu_t[c] = t; cpu_a[c] = a; cpu_m[c] = m; cpu_seen[c] = 1;
    }
    if (!has_pst) return;
    if (!hands_off) {
        int p = driven ? cpu_req[c] : 0;
        if (p < 0) p = 0;
        if (p > npst - 1) p = npst - 1;
        uint64_t v = rdmsr(MSR_PST_CTL);
        if ((int)(v & 7) != p) wrmsr(MSR_PST_CTL, (v & ~7ull) | (uint64_t)p);
        if (has_cpb) {
            int on = driven ? boost_on && !fw_cpb_dis : !fw_cpb_dis;   /* never more than the firmware allows */
            uint64_t h = rdmsr(MSR_HWCR), w = on ? h & ~HWCR_CPB_DIS : h | HWCR_CPB_DIS;
            if (w != h) wrmsr(MSR_HWCR, w);
        }
    }
    cpu_pst[c] = (int)(rdmsr(MSR_PST_STAT) & 7);
}

static void cpu_pass(void)
{
    if ((!has_pst && !has_eff) || smp_cpu_index() != 0) return;
    smp_run(on_cpu, throttled() ? (void *)1 : 0);
}

/* ------------------------------------------------------------ files */
static ssize_t give(const char *b, int len, void *buf, size_t n, uint64_t off)
{
    if (off >= (uint64_t)len) return 0;
    size_t r = (size_t)len - (size_t)off < n ? (size_t)len - (size_t)off : n;
    memcpy(buf, b + off, r);
    return (ssize_t)r;
}

static ssize_t ps_read(void *ctx, void *buf, size_t n, uint64_t off, int flags)
{
    (void)ctx; (void)flags;
    char b[64 * NCPU + 256];
    int len = ksnprintf(b, sizeof b, "pstates %d", has_pst ? npst : 0);
    for (int i = 0; has_pst && i < npst; i++) len += ksnprintf(b + len, sizeof b - (size_t)len, " %d", pst_mhz[i]);
    len += ksnprintf(b + len, sizeof b - (size_t)len, "\nboost %d %d cppc %d eff %d threads %d tsc %d\n", has_cpb, fw_cpb_dis,
                     has_cppc, has_eff, nthreads, ref_mhz);
    for (int c = 0; c < NCPU; c++)
        if (cpu_seen[c] || (has_pst && !has_eff && c < nthreads))
            len += ksnprintf(b + len, sizeof b - (size_t)len, "cpu %d %d %d %d %d\n", c, cpu_load[c], cpu_mhz[c], cpu_pst[c],
                             driven ? cpu_req[c] : 0);
    return give(b, len, buf, n, off);
}

/* "req all <P>", "req <cpu> <P>", "boost 0|1", "default" (one per line) */
static ssize_t ps_write(void *ctx, const void *buf, size_t n, uint64_t off, int flags)
{
    (void)ctx; (void)off; (void)flags;
    const char *s = buf;
    size_t i = 0;
    while (i < n) {
        char c[48];
        size_t k = 0;
        while (i < n && s[i] != '\n') { if (k < sizeof c - 1) c[k++] = s[i]; i++; }
        if (i < n) i++;
        c[k] = 0;
        if (!k) continue;
        char *e;
        if (!strcmp(c, "default")) {
            if (driven) klog(KLOG_INFO, "powerplan: CPUs back to the firmware's default (asked)");
            driven = 0;
        } else if (!strncmp(c, "boost ", 6)) {
            boost_on = c[6] == '1';
            driven = 1;
        } else if (!strncmp(c, "req all ", 8)) {
            int p = (int)kstrtol(c + 8, 0, 10);
            if (p < 0 || p > 7) return -EINVAL;
            for (int x = 0; x < NCPU; x++) cpu_req[x] = p;
            driven = 1;
        } else if (!strncmp(c, "req ", 4)) {
            int x = (int)kstrtol(c + 4, &e, 10), p = (int)kstrtol(e, 0, 10);
            if (x < 0 || x >= NCPU || p < 0 || p > 7) return -EINVAL;
            cpu_req[x] = p;
            driven = 1;
        } else return -EINVAL;
    }
    last_word = clock_ms();
    next_ms = 0;                           /* the poller applies it on its next pass */
    return (ssize_t)n;
}
static const struct vfs_node_ops ps_ops = { .read = ps_read, .write = ps_write };

/* /proc/cpumhz (only with APERF/MPERF): line 1 the average of every CPU's
 * clock in MHz, line 2 each CPU's ("-" = not reached); empty until the
 * first sample.  The desktop's corner shows line 1 as "CPU 2.9 GHz". */
static ssize_t mhz_read(void *ctx, void *buf, size_t n, uint64_t off, int flags)
{
    (void)ctx; (void)flags;
    char b[400];
    int len = 0, sum = 0, k = 0, tot = 0;
    for (int c = 0; c < NCPU; c++) {
        if (cpu_seen[c] && c >= tot) tot = c + 1;
        if (cpu_seen[c] && cpu_mhz[c] > 0) { sum += cpu_mhz[c]; k++; }
    }
    if (nthreads > tot && nthreads <= NCPU) tot = nthreads;
    if (k) {
        len = ksnprintf(b, sizeof b, "%d\n", sum / k);
        for (int c = 0; c < tot; c++)
            len += cpu_seen[c] ? ksnprintf(b + len, sizeof b - (size_t)len, c ? " %d" : "%d", cpu_mhz[c])
                               : ksnprintf(b + len, sizeof b - (size_t)len, c ? " -" : "-");
        len += ksnprintf(b + len, sizeof b - (size_t)len, "\n");
    }
    if (off >= (uint64_t)len) return 0;
    size_t r = (size_t)len - (size_t)off < n ? (size_t)len - (size_t)off : n;
    memcpy(buf, b + off, r);
    return (ssize_t)r;
}
static const struct vfs_node_ops mhz_ops = { .read = mhz_read };

/* ------------------------------------------------------------ the module */
static int pp_poll(void *arg)
{
    (void)arg;
    uint64_t now = clock_ms();
    if (now < next_ms) return 0;
    next_ms = now + 1000;
    if (driven && now - last_word > LEASE_MS) {
        driven = 0;
        klog(KLOG_WARN, "powerplan: CPUs back to the firmware's default (no word from the power daemon for 10 s)");
    }
    cpu_pass();
    return 0;
}

static int pp_probe(struct module *self, const struct pci_dev *d)
{
    if (bound) return -ENODEV;
    bound = d;
    cpu_probe();
    vfs_synth_node_mod("/proc/cpupstate", S_IFREG | 0644, 0, &ps_ops, 0, self);
    if (has_eff) vfs_synth_node_mod("/proc/cpumhz", S_IFREG | 0444, 0, &mhz_ops, 0, self);
    mod_poller_add(self, pp_poll, 0);
    cpu_pass();
    return 0;
}

/* going away: the CPUs back to the firmware's default (P0, boost) */
static void pp_remove(struct module *self, const struct pci_dev *d, int handover)
{
    (void)self; (void)d; (void)handover;
    driven = 0;
    if (has_pst && smp_cpu_index() == 0) smp_run(on_cpu, throttled() ? (void *)1 : 0);
    bound = 0;
}

MOD_INFO_BEGIN("powerplan", "2.0", "CPU speed: AMD P-states per CPU, load, clock (plans: dv-power)")
    .npci = 1, .pci = { { MOD_ANY_ID, MOD_ANY_ID, 0x06, 0x01 } },
    .probe = pp_probe, .remove = pp_remove,
MOD_INFO_END
