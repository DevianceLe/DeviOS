// SPDX-License-Identifier: GPL-2.0-only
/* Follows Linux's coretemp (Copyright (C) 2007 Rudolf Marek). */
/* Written for DeviOS: Copyright (c) 2026 DevianceLe. */
/* sensors_coretemp.c -- part of the module "sensors" (included by sensors.c):
 * Intel's digital thermal sensor.  Reading only.
 *
 * The logic follows Linux's drivers/hwmon/coretemp.c (GPL-2.0; read from the
 * v6.12 tag) and Intel's SDM, vol. 4 (the MSRs):
 *   - CPUID 6 EAX bit 0: the digital thermal sensor; bit 6: the package's;
 *   - TjMax: MSR 0x1A2 (TEMPERATURE_TARGET) bits 23:16, read only on family 6
 *     from model 0x1A on (the old Atoms excepted, which have no such MSR);
 *     anything outside 60-130 or no MSR: 100 degrees, as coretemp's default;
 *   - each core: MSR 0x19C (THERM_STATUS), bit 31 the reading is valid, bits
 *     22:16 the degrees below TjMax; read on every CPU (smp_run, CPU 0 only),
 *     a hyperthread's sibling reads the same core (the core is the x2APIC id
 *     shifted by CPUID 0xB's SMT width);
 *   - the package: MSR 0x1B1 (PACKAGE_THERM_STATUS) bits 22:16, on CPU 0.
 * The CPU figure is the package's, else the hottest core's.  Not under a
 * hypervisor (no MSRs there to read).
 * smp_run leaves out an AP that is busy with a task (a program's worker can
 * hold one for good): its core keeps its last figure, marked busy ("*"), and
 * one that has given none yet is counted ("N busy, no reading yet"). */

static int intel, intel_pkg, intel_tjmax = 100, intel_smt, intel_b;   /* intel_b: CPUID 0xB gives the x2APIC id */
static int ic_mc[SMP_MAX_CPUS], ic_core[SMP_MAX_CPUS], ic_said[SMP_MAX_CPUS];   /* per CPU index: its last valid m degC, its core */
static uint32_t ic_gen[SMP_MAX_CPUS], ic_vgen[SMP_MAX_CPUS], ic_now;           /* the pass that ran on it, that read it valid */
static int ic_never;                      /* CPUs that have never run a pass (busy since the start) */
static int pkg_mc = -1;
#define NCORE SMP_MAX_CPUS              /* every core of an i7-14700F (20): 16 left four out */
static int ncore, core_no[NCORE], core_mc[NCORE], core_busy[NCORE];   /* the cores, ascending; their figures; old ones */

static int intel_x2(void)                 /* CPUID 0xB is there and has an SMT level */
{
    uint32_t r[4];
    cpuid_sub(0, 0, r);
    if (r[0] < 0xB) return 0;
    cpuid_sub(0xB, 0, r);
    return r[1] != 0 && (r[2] >> 8 & 0xFF) == 1;
}

static void intel_probe(void)
{
    uint32_t r[4], brand[13];
    cpuid_sub(0, 0, r);
    if (r[1] != 0x756E6547 || r[0] < 6) return;           /* "GenuineIntel" with leaf 6 */
    cpuid_sub(1, 0, r);
    if (r[2] >> 31 & 1) return;                           /* a hypervisor */
    int fam = (int)(r[0] >> 8 & 15), model = (int)(r[0] >> 4 & 15);
    if (fam == 6 || fam == 15) model |= (int)(r[0] >> 12 & 0xF0);
    cpuid_sub(6, 0, r);
    if (!(r[0] & 1)) return;
    intel_pkg = (int)(r[0] >> 6 & 1);
    int tj = 0;
    if (fam == 6 && model >= 0x1A && model != 0x1C && model != 0x26 && model != 0x27 && model != 0x35 && model != 0x36)
        tj = (int)(rdmsr(0x1A2) >> 16 & 0xFF);
    intel_tjmax = tj >= 60 && tj <= 130 ? tj : 100;
    if ((intel_b = intel_x2())) { cpuid_sub(0xB, 0, r); intel_smt = (int)(r[0] & 31); }
    for (int i = 0; i < SMP_MAX_CPUS; i++) ic_mc[i] = -1;
    for (int i = 0; i < 3; i++) cpuid_sub(0x80000002u + (uint32_t)i, 0, brand + i * 4);
    brand[12] = 0;
    const char *b = (const char *)brand;
    while (*b == ' ') b++;
    for (int i = 47; i >= 0 && (((char *)brand)[i] == ' ' || !((char *)brand)[i]); i--) ((char *)brand)[i] = 0;
    intel = 1;
    ksnprintf(cpu_what, sizeof cpu_what, "%s (family 6 model %xh), TjMax %d" DEG "C%s", b, (unsigned)model, intel_tjmax,
              tj && tj == intel_tjmax ? "" : " (default)");
}

static void intel_cpu(int part, int parts, void *arg)   /* smp_run: each CPU its own slot */
{
    (void)part; (void)parts; (void)arg;
    int c = smp_cpu_index();
    if (c < 0 || c >= SMP_MAX_CPUS) return;
    uint32_t r[4], apic;
    if (intel_b) { cpuid_sub(0xB, 0, r); apic = r[3]; }
    else { cpuid_sub(1, 0, r); apic = r[1] >> 24; }
    uint64_t v = rdmsr(0x19C);
    ic_core[c] = (int)(apic >> intel_smt);
    ic_gen[c] = ic_now;
    if (v >> 31 & 1) { ic_mc[c] = (intel_tjmax - (int)(v >> 16 & 0x7F)) * 1000; ic_vgen[c] = ic_now; }
}

static void intel_sample(void)            /* CPU 0 */
{
    if (!intel || smp_cpu_index() != 0) return;
    ic_now++;
    smp_run(intel_cpu, 0);
    pkg_mc = intel_pkg ? (intel_tjmax - (int)(rdmsr(0x1B1) >> 16 & 0x7F)) * 1000 : -1;
    int n = 0, seen = 0;                  /* the cores, ascending; a figure older than 2 passes is marked busy */
    for (int c = 0; c < SMP_MAX_CPUS; c++) {
        seen += ic_gen[c] != 0;
        if (ic_gen[c] && ic_now - ic_gen[c] >= 5 && !ic_said[c]) {
            ic_said[c] = 1;
            klog(KLOG_INFO, "sensors: CPU %d (core %d) sits out of the readings (busy with a task): its last figure stays, marked busy", c, ic_core[c]);
        } else if (ic_gen[c] == ic_now && ic_vgen[c] != ic_now && !ic_said[c] && ic_now > 5) {
            ic_said[c] = 1;
            klog(KLOG_INFO, "sensors: CPU %d (core %d) gives no valid reading", c, ic_core[c]);
        }
        if (!ic_vgen[c]) continue;
        int busy = ic_now - ic_vgen[c] > 2, k = 0;
        while (k < n && core_no[k] < ic_core[c]) k++;
        if (k < n && core_no[k] == ic_core[c]) {   /* a sibling: the fresher, then the hotter */
            if ((core_busy[k] && !busy) || (busy == core_busy[k] && ic_mc[c] > core_mc[k])) { core_mc[k] = ic_mc[c]; core_busy[k] = busy; }
            continue;
        }
        if (n == NCORE) continue;
        for (int j = n; j > k; j--) { core_no[j] = core_no[j - 1]; core_mc[j] = core_mc[j - 1]; core_busy[j] = core_busy[j - 1]; }
        core_no[k] = ic_core[c];
        core_mc[k] = ic_mc[c];
        core_busy[k] = busy;
        n++;
    }
    ncore = n;
    typedef int (*count_fn)(void);
    count_fn all = (count_fn)(uintptr_t)mod_symbol("smp_cpus");
    static int said;
    ic_never = all && all() > seen ? all() - seen : 0;
    if (ic_never && !said && ic_now >= 3) {
        said = 1;
        klog(KLOG_INFO, "sensors: %d of %d CPUs have run no reading since the start (busy with a task)", ic_never, all());
    }
}

static int intel_mc(void)                 /* the package, else the hottest core; -1 none */
{
    if (pkg_mc >= 0) return pkg_mc;
    int t = -1;
    for (int k = 0; k < ncore; k++) if (!core_busy[k] && core_mc[k] > t) t = core_mc[k];
    return t;
}
