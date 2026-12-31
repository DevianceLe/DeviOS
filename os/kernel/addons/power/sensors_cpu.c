/* sensors_cpu.c -- part of the module "sensors" (included by sensors.c, after sensors_coretemp.c):  Reading only, never under a hypervisor.
 *
 * Power: RAPL's package energy counter, as Linux's intel_rapl reads it:
 *   - Intel: MSR_RAPL_POWER_UNIT 0x606 (the energy unit is 1/2^ESU J, bits 12:8) and MSR_PKG_ENERGY_STATUS 0x611 (bits 31:0, it wraps);
 *     family 6 from Sandy Bridge (model 2Ah) on, without the models that have none (2Ch, 2Eh, 2Fh: Westmere and Nehalem servers;
 *     35h, 36h: Cedarview);
 *   - AMD: CPUID 8000_0007h EDX bit 14 (RAPL), MSR 0xC0010299 (the unit) and 0xC001029B (the package's counter), Zen (family 17h on).
 *   The watts are the counter's step over the poller's 2 s, on CPU 0 (the counter is the package's: one socket, as every machine here).
 * Facts:
 *   - cores: Intel: the cores the per-CPU pass found (sensors_coretemp.c), once every CPU has run it (right on a hybrid part, where
 *     CPUID's widths count a P-core's two threads for every core); else threads / CPUID 0Bh's SMT count, not on a hybrid part;
 *     AMD: threads / (CPUID 8000_001Eh EBX[15:8] + 1);
 *   - threads: smp_cpus();
 *   - base MHz: Intel CPUID 16h EAX (Skylake on), else MSR_PLATFORM_INFO 0xCE bits 15:8 x 100 MHz (the same models as TjMax's MSR); AMD P-state 0 (MSR
 *   0xC0010064, bit
 *     63 enabled): Zen 1-4 200 x FID / DID, Zen 5 (family 1Ah) FID x 5.
 * Lines for programs: "@cpuw MILLIWATTS" (once two readings are there) and "@cpufacts CORES THREADS BASE_MHZ" (0: not known); the
 * tooltip gets "CPU power  45.2 W". */

static int rapl_on, rapl_esu, rapl_mw = -1;   /* 1 Intel, 2 AMD; the energy unit's power of two; the last figure, -1 none yet */
static uint32_t rapl_msr, rapl_last;
static uint64_t rapl_t;
static int cf_tpc, cf_hybrid, cf_base;        /* threads per core from CPUID (0: not known), an Intel hybrid part, base MHz (0) */

static void cpu_facts_probe(void)
{
    uint32_t r[4];
    if (hyper) return;
    cpuid_sub(0, 0, r);
    uint32_t max = r[0], ven = r[1];
    cpuid_sub(1, 0, r);
    int fam = (int)(r[0] >> 8 & 15), model = (int)(r[0] >> 4 & 15);
    if (fam == 6 || fam == 15) model |= (int)(r[0] >> 12 & 0xF0);
    if (fam == 15) fam += (int)(r[0] >> 20 & 255);
    cpuid_sub(0x80000000u, 0, r);
    uint32_t xmax = r[0];
    if (ven == 0x756E6547 && intel && fam == 6) {           /* "GenuineIntel" whose thermal sensor intel_probe found */
        if (max >= 0x16) { cpuid_sub(0x16, 0, r); cf_base = (int)(r[0] & 0xFFFF); }      /* Skylake on: the base clock in MHz */
        if (!cf_base && model >= 0x1A && model != 0x1C && model != 0x26 && model != 0x27 && model != 0x35 && model != 0x36)
            cf_base = (int)(rdmsr(0xCE) >> 8 & 0xFF) * 100;
        if (max >= 0xB) { cpuid_sub(0xB, 0, r); if ((r[2] >> 8 & 0xFF) == 1) cf_tpc = (int)(r[1] & 0xFFFF); }
        if (max >= 7) { cpuid_sub(7, 0, r); cf_hybrid = (int)(r[3] >> 15 & 1); }
        if (model >= 0x2A && model != 0x2C && model != 0x2E && model != 0x2F && model != 0x35 && model != 0x36) {
            rapl_on = 1;
            rapl_esu = (int)(rdmsr(0x606) >> 8 & 31);
            rapl_msr = 0x611;
        }
    } else if (ven == 0x68747541 && zen) {                   /* "AuthenticAMD", Zen (zen_probe) */
        uint64_t p0 = rdmsr(0xC0010064u);
        if (p0 >> 63) {
            if (fam >= 0x1A) cf_base = (int)(p0 & 0xFFF) * 5;
            else if (p0 >> 8 & 0x3F) cf_base = 200 * (int)(p0 & 0xFF) / (int)(p0 >> 8 & 0x3F);
        }
        if (xmax >= 0x8000001Eu) { cpuid_sub(0x8000001Eu, 0, r); cf_tpc = (int)(r[1] >> 8 & 0xFF) + 1; }
        if (xmax >= 0x80000007u) {
            cpuid_sub(0x80000007u, 0, r);
            if (r[3] >> 14 & 1) { rapl_on = 2; rapl_esu = (int)(rdmsr(0xC0010299u) >> 8 & 31); rapl_msr = 0xC001029Bu; }
        }
    }
    if (cf_base < 100 || cf_base > 10000) cf_base = 0;
    if (rapl_on) {
        rapl_last = (uint32_t)rdmsr(rapl_msr);
        rapl_t = clock_ms();
        klog(KLOG_INFO, "sensors: package power from RAPL (%s, unit 1/2^%d J)", rapl_on == 1 ? "Intel" : "AMD", rapl_esu);
    }
}

static void rapl_sample(void)               /* the poller (CPU 0), every 2 s */
{
    if (!rapl_on) return;
    uint64_t now = clock_ms();
    if (now - rapl_t < 500) return;
    uint32_t e = (uint32_t)rdmsr(rapl_msr), d = e - rapl_last;   /* the counter wraps at 32 bits */
    uint64_t mw = ((uint64_t)d * 1000000u >> rapl_esu) / (now - rapl_t);
    rapl_last = e;
    rapl_t = now;
    rapl_mw = mw > 2000000 ? -1 : (int)mw;  /* 2 kW: not a reading */
}

static void cpu_facts(int *cores, int *threads)
{
    typedef int (*count_fn)(void);
    count_fn all = (count_fn)(uintptr_t)mod_symbol("smp_cpus");
    int n = all ? all() : 0, k = 0;
    *threads = n;
    *cores = 0;
    if (intel && n > 0 && !ic_never) {      /* every CPU has run the pass: its cores */
        for (int c = 0; c < SMP_MAX_CPUS; c++) {
            if (!ic_gen[c]) continue;
            int seen = 0;
            for (int d = 0; d < c && !seen; d++) seen = ic_gen[d] && ic_core[d] == ic_core[c];
            k += !seen;
        }
        *cores = k;
    }
    if (!*cores && !cf_hybrid && cf_tpc > 0 && n > 0 && n % cf_tpc == 0) *cores = n / cf_tpc;
}

static int cpu_lines(char *b, size_t cap, int n)   /* the lines for programs */
{
    int cores, threads;
    cpu_facts(&cores, &threads);
    if (rapl_mw >= 0) n = cat(b, cap, n, "@cpuw %d\n", rapl_mw);
    if (threads > 0) n = cat(b, cap, n, "@cpufacts %d %d %d\n", cores, threads, cf_base);
    return n;
}
