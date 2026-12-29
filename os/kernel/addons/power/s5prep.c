/* s5prep.c -- what Linux does before S5, with the AML interpreter (aml.c).  Part of acpi.ko (acpi_mod.c includes
 * it after aml.c and before power.c).
 *
 * Linux, on power-off: _TTS(5) (its reboot notifier); the drivers' shutdown arms wake-on-LAN (pci_enable_wake: the
 * device's _DSW/_PSW); acpi_sleep_prepare(5): every wake-enabled device whose _PRW says it wakes from S5 gets its
 * power resources on, _DSW(1, 5, 3) or _PSW(1), and its GPE in the wake mask; _PTS(5); \_SI._SST(0); then
 * acpi_hw_legacy_sleep: all GPEs off, the wake GPEs on, SLP_TYP, SLP_EN.
 *
 * s5_prepare does the AML half of that before power.c's pw_off arms the network cards (net_arm_wol) and writes
 * SLP_EN: it reads the DSDT and SSDTs, runs _TTS(5), finds each network card's node (aml_pci_node) and its _PRW,
 * then its bridges' when the card has none (as acpi_pci_propagate_wakeup); for a _PRW that wakes from S5: power
 * resources, _DSW/_PSW, its GPE kept on through S5; then _PTS(5) and \_SI._SST(0).  Each of these runs only when
 * aml_check found nothing in any of its branches that DeviOS cannot do (an Embedded Controller region, say): all or
 * nothing, never half a _PTS.  This add-on goes to every machine, and those that fail the check stay as before.
 * One difference from Linux:
 * _PTS runs before net_arm_wol, not after, so that its log line still reaches the PC (after net_arm_wol the card
 * sends nothing more).  None of the boards' _PTS touches a network card or its port.
 *
 * Which order of the BIOS's sleep SMI (s5_bios_first): Intel's chipsets call the BIOS's sleep handler at SLP_EN when
 * SLP_SMI_EN is set, which every board's _PTS does (SPTS).  Under Linux and Windows that handler always runs, and on
 * Dell's boards it is the only firmware code left that can arm a slot card's wake: their _PRW all stop at S4 (so
 * Linux keeps no GPE for S5 either), and the test PC's _PTS(5) does nothing for wake at all.  the second test PC's
 * handler (ASRock, AMI) hangs, so power.c's try 1 is the chipset alone.  Dell firmware (the FADT's OEM ID "DELL")
 * with a network card behind a bridge (in a slot): the BIOS's handler first, the chipset alone second.  Anything
 * else: as before. power.s5smi=bios|chipset on the command line decides instead.  power.aml=0 runs no AML at all
 * (the power-off as it was before aml-wake; the order of the tries still as above).
 *
 * The boot check (s5_probe, from ac_init): the same tables and _PRW evaluations with every write and every port
 * read refused (aml_set_probe), memory read only below the PCI windows; one log line says what the power-off will
 * do.  Nothing personal is logged: object paths, PCI addresses and GPE numbers only. */
#include "aml.h"

struct s5io {
    int probe;
    uint64_t mmio_lo;           /* the boot check reads no memory from here up (the lowest 32-bit memory BAR) */
    uint64_t mapped;            /* above 4 GiB: the 2 MiB page last given to mem_map_mmio */
    uint32_t dropped;           /* accesses to legacy ports dropped, as Linux drops them */
};

/* ACPICA's protected ports (acpi_protected_ports, for firmware that asks for Windows): DMA, PIC, PIT, RTC, CMOS, the
 * DMA pages, A20/reset 0x92, ELCR, PCI's 0xCF8 */
static const uint16_t s5_ports[][2] = { { 0x00, 0x0F }, { 0x20, 0x21 }, { 0x40, 0x43 }, { 0x48, 0x4B }, { 0x70, 0x71 },
    { 0x74, 0x76 }, { 0x81, 0x83 }, { 0x87, 0x87 }, { 0x89, 0x8B }, { 0x8F, 0x8F }, { 0x90, 0x92 },
    { 0xA0, 0xA1 }, { 0xC0, 0xDF }, { 0x4D0, 0x4D1 }, { 0xCF8, 0xCFF } };
static int s5_prot(uint64_t p)
{
    for (unsigned i = 0; i < sizeof s5_ports / sizeof s5_ports[0]; i++) if (p >= s5_ports[i][0] && p <= s5_ports[i][1]) return 1;
    return 0;
}

static volatile void *s5_mem(struct s5io *s, uint64_t addr, int bytes)
{
    if (addr + (uint64_t)bytes > ((uint64_t)1 << 32)) {         /* below 4 GiB everything is mapped (the MTRRs make the PCI windows uncached) */
        if (s->probe) return 0;
        uint64_t page = addr & ~(uint64_t)0x1FFFFF;
        if (page != s->mapped || ((addr + (uint64_t)bytes - 1) & ~(uint64_t)0x1FFFFF) != page) {
            if (mem_map_mmio(addr, (uint64_t)bytes)) return 0;
            s->mapped = page;
        }
    } else if (s->probe && (addr < 0x100000 || addr + (uint64_t)bytes > s->mmio_lo)) return 0;
    return (volatile void *)(uintptr_t)addr;
}

static int s5_rd(void *h, int space, uint64_t addr, int bits, uint64_t *v)
{
    struct s5io *s = h;
    int n = bits / 8;
    *v = 0;
    if (space == AML_SPACE_MEM) {
        volatile void *p = s5_mem(s, addr, n);
        if (!p) return -1;
        if (n == 1) *v = *(volatile uint8_t *)p;
        else if (n == 2) *v = *(volatile uint16_t *)p;
        else if (n == 4) *v = *(volatile uint32_t *)p;
        else *v = *(volatile uint64_t *)p;
        return 0;
    }
    if (space == AML_SPACE_IO) {
        if (s->probe || addr + (uint64_t)n > 0x10000) return -1;
        int prot = 0;
        for (int i = 0; i < n; i++) prot |= s5_prot(addr + (uint64_t)i);
        if (!prot) {
            if (n == 1) *v = inb((uint16_t)addr);
            else if (n == 2) *v = inw((uint16_t)addr);
            else *v = inl((uint16_t)addr);
            return 0;
        }
        for (int i = 0; i < n; i++) {                           /* bytes, the protected ones read as 0 */
            if (s5_prot(addr + (uint64_t)i)) { s->dropped++; continue; }
            *v |= (uint64_t)inb((uint16_t)(addr + (uint64_t)i)) << (8 * i);
        }
        return 0;
    }
    if (space == AML_SPACE_PCI) {
        struct pci_dev d;
        memset(&d, 0, sizeof d);
        d.bus = (uint8_t)(addr >> 20);
        d.dev = (uint8_t)((addr >> 15) & 31);
        d.fn = (uint8_t)((addr >> 12) & 7);
        uint16_t off = (uint16_t)(addr & 0xFFF);
        if (n == 1) *v = pci_read8(&d, off);
        else if (n == 2) *v = pci_read16(&d, off);
        else if (n == 4) *v = pci_read32(&d, off);
        else return -1;
        return 0;
    }
    return -1;
}

static int s5_wr(void *h, int space, uint64_t addr, int bits, uint64_t v)
{
    struct s5io *s = h;
    int n = bits / 8;
    if (s->probe) return -1;
    if (space == AML_SPACE_MEM) {
        volatile void *p = s5_mem(s, addr, n);
        if (!p) return -1;
        if (n == 1) *(volatile uint8_t *)p = (uint8_t)v;
        else if (n == 2) *(volatile uint16_t *)p = (uint16_t)v;
        else if (n == 4) *(volatile uint32_t *)p = (uint32_t)v;
        else *(volatile uint64_t *)p = v;
        return 0;
    }
    if (space == AML_SPACE_IO) {
        if (addr + (uint64_t)n > 0x10000) return -1;
        int prot = 0;
        for (int i = 0; i < n; i++) prot |= s5_prot(addr + (uint64_t)i);
        if (!prot) {
            if (n == 1) outb((uint16_t)addr, (uint8_t)v);
            else if (n == 2) outw((uint16_t)addr, (uint16_t)v);
            else outl((uint16_t)addr, (uint32_t)v);
            return 0;
        }
        for (int i = 0; i < n; i++) {
            if (s5_prot(addr + (uint64_t)i)) { s->dropped++; continue; }
            outb((uint16_t)(addr + (uint64_t)i), (uint8_t)(v >> (8 * i)));
        }
        return 0;
    }
    if (space == AML_SPACE_PCI) {
        struct pci_dev d;
        memset(&d, 0, sizeof d);
        d.bus = (uint8_t)(addr >> 20);
        d.dev = (uint8_t)((addr >> 15) & 31);
        d.fn = (uint8_t)((addr >> 12) & 7);
        uint16_t off = (uint16_t)(addr & 0xFFF);
        if (n == 1) pci_write8(&d, off, (uint8_t)v);
        else if (n == 2) pci_write16(&d, off, (uint16_t)v);
        else if (n == 4) pci_write32(&d, off, (uint32_t)v);
        else return -1;
        return 0;
    }
    return -1;
}

static void s5_stall(void *h, uint32_t us) { (void)h; delay_us(us); }
static void *s5_alloc(void *h, size_t n) { (void)h; return kmalloc(n); }
static void s5_release(void *h, void *p) { (void)h; kmfree(p); }

/* the DSDT (from the FADT) and every SSDT the XSDT (else the RSDT) lists */
static int s5_tables(const volatile uint8_t *facp, const uint8_t **list, uint32_t *lens, int cap)
{
    int n = 0;
    uint32_t flen = rd32(facp + 4);
    uint64_t d = flen >= 148 ? rd64(facp + 140) : 0;
    if (!d) d = rd32(facp + 40);
    if (d && d < ((uint64_t)1 << 32) && eq((const volatile uint8_t *)(uintptr_t)d, "DSDT", 4)) {
        list[n] = (const uint8_t *)(uintptr_t)d;
        lens[n++] = rd32(list[0] + 4);
    }
    if (!n) return 0;
    uint32_t ebda = (uint32_t)(*(volatile uint16_t *)0x40E) << 4;
    const volatile uint8_t *rsdp = 0;
    if (ebda >= 0x80000 && ebda < 0xA0000) rsdp = rsdp_scan(ebda, ebda + 1024);
    if (!rsdp) rsdp = rsdp_scan(0xE0000, 0x100000);
    if (!rsdp) return n;
    uint64_t x = rsdp[15] >= 2 ? rd64(rsdp + 24) : 0;
    int wide = x && x < ((uint64_t)1 << 32) && eq((const volatile uint8_t *)(uintptr_t)x, "XSDT", 4);
    uint64_t root = wide ? x : rd32(rsdp + 16);
    if (!root || root >= ((uint64_t)1 << 32)) return n;
    const volatile uint8_t *rt = (const volatile uint8_t *)(uintptr_t)root;
    uint32_t rlen = rd32(rt + 4);
    if (rlen < 36 || rlen > 65536) return n;
    uint32_t cnt = (rlen - 36) / (wide ? 8 : 4);
    for (uint32_t i = 0; i < cnt && n < cap; i++) {
        uint64_t t = wide ? rd64(rt + 36 + 8 * i) : rd32(rt + 36 + 4 * i);
        if (!t || t >= ((uint64_t)1 << 32)) continue;
        const volatile uint8_t *p = (const volatile uint8_t *)(uintptr_t)t;
        uint32_t len = rd32(p + 4);
        if (!eq(p, "SSDT", 4) || len < 36 || len > (16u << 20)) continue;
        list[n] = (const uint8_t *)(uintptr_t)t;
        lens[n++] = len;
    }
    return n;
}

static struct aml *s5_open(const volatile uint8_t *facp, struct s5io *s, const struct aml_io *io)
{
    const uint8_t *list[32];
    uint32_t lens[32];
    int n = s5_tables(facp, list, lens, 32);
    if (!n) return 0;
    struct aml *a = aml_open(io);
    if (!a) return 0;
    aml_set_probe(a, s->probe);
    for (int i = 0; i < n; i++) aml_load(a, list[i], lens[i]);
    return a;
}

/* the lowest 32-bit memory BAR: the boot check reads memory below it only */
static uint64_t s5_mmio_lo(void)
{
    uint64_t lo = 0xFEC00000u;
    for (int i = 0; pci_get(i); i++) {
        const struct pci_dev *d = pci_get(i);
        for (int b = 0; b < 6; b++)
            if (d->bar_size[b] && !d->bar_io[b] && d->bar[b] && d->bar[b] < lo) lo = d->bar[b];
    }
    return lo;
}

/* the network cards that can wake: Ethernet (class 02, subclass 00; DeviOS arms no wake-on-WLAN) with PME from D3cold
 * or D3hot */
static int s5_wake_capable(const struct pci_dev *d)
{
    if (d->class_code != 2 || d->subclass != 0) return 0;
    int pm = pci_find_cap(d, PCI_CAP_PM);
    return pm && (pci_read16(d, (uint16_t)(pm + 2)) & 0xC000);
}

/* Dell's boards: the BIOS's sleep handler first when an Ethernet card behind a PCIe bridge (in a slot, or a chip of its
 * own; not the chipset's port on bus 0) may wake (top of file) */
static int s5_bios_first(const volatile uint8_t *facp, const char **why)
{
    if (!cpu_intel()) { *why = "one try: no Intel sleep SMI"; return 0; }
    const char *c = kcmdline_get("power.s5smi");
    if (c && !strcmp(c, "bios")) { *why = "power.s5smi=bios"; return 1; }
    if (c && !strcmp(c, "chipset")) { *why = "power.s5smi=chipset"; return 0; }
    int slot = 0;
    for (int i = 0; pci_get(i); i++)
        if (pci_get(i)->bus && s5_wake_capable(pci_get(i))) slot = 1;
    if (eq(facp + 10, "DELL", 4) && slot) { *why = "Dell firmware, a network card in a slot"; return 1; }
    *why = 0;
    return 0;
}

#define S5_KEEP_MAX 8
struct s5plan {
    int bios_first;
    const char *order_why;
    int nkeep;
    uint16_t keep[S5_KEEP_MAX];         /* GPEs a _PRW keeps on through S5 */
    char line[400];
};

static void s5_add(char *b, int cap, const char *s)
{
    int k = (int)strlen(b);
    while (*s && k < cap - 1) b[k++] = *s++;
    b[k] = 0;
}

/* the device's own child `name` (aml_find also searches the scopes above for a single name) */
static struct aml_node *s5_own(struct aml *a, struct aml_node *n, const char *name)
{
    struct aml_node *c = aml_find(a, n, name);
    return c && aml_parent(c) == n ? c : 0;
}

static int s5_aml_off(void)
{
    const char *c = kcmdline_get("power.aml");
    return c && !strcmp(c, "0");
}

/* path under scope, when aml_check finds nothing it could stop on: 1 run, 0 absent, -1 stopped while running, -2 not
 * run (the check's reason in aml_why) */
static int s5_run(struct aml *a, struct aml_node *scope, const char *path, int argc, const uint64_t *argv, uint64_t *ret)
{
    int c = aml_check(a, scope, path);
    if (c <= 0) return c < 0 ? -2 : 0;
    return aml_call(a, scope, path, argc, argv, ret);
}

static const char *s5_rc(int rc) { return rc > 0 ? "run" : rc == 0 ? "none" : rc == -1 ? "STOPPED" : "not run"; }

/* each wake-capable card: its node, its _PRW (or its bridges' when it has none); with act, a _PRW that wakes from S5
 * gets its power resources on, _DSW(1, 5, 3) or _PSW(1), and its GPE kept.  Text into p->line. */
static void s5_cards(struct aml *a, struct s5plan *p, int act)
{
    char t[160];
    int cards = 0;
    for (int i = 0; pci_get(i) && cards < 6; i++) {
        const struct pci_dev *d = pci_get(i);
        if (!s5_wake_capable(d)) continue;
        cards++;
        struct aml_node *n = aml_pci_node(a, d->bus, d->dev, d->fn), *at = n;
        char path[64] = "no node";
        if (n) aml_path(n, path, sizeof path);
        int gpe = -1, sleep = 0, rc = 0, np = 0;
        struct aml_node *pw[4];
        for (int up = 0; at && up < 4; up++, at = aml_parent(at)) {      /* the card's own _PRW, else its bridges' */
            rc = aml_prw(a, at, &gpe, &sleep, pw, &np, 4);
            if (rc) break;
        }
        if (rc > 0 && at != n) { char bp[64]; aml_path(at, bp, sizeof bp); ksnprintf(t, sizeof t, "; %02x:%02x.%x %s: %s's _PRW: GPE %02x to S%d", d->bus, d->dev, d->fn, path, bp, gpe, sleep); }
        else if (rc > 0) ksnprintf(t, sizeof t, "; %02x:%02x.%x %s: _PRW GPE %02x to S%d", d->bus, d->dev, d->fn, path, gpe, sleep);
        else if (rc < 0) ksnprintf(t, sizeof t, "; %02x:%02x.%x %s: _PRW failed (%s)", d->bus, d->dev, d->fn, path, aml_why(a));
        else ksnprintf(t, sizeof t, "; %02x:%02x.%x %s: no _PRW", d->bus, d->dev, d->fn, path);
        s5_add(p->line, (int)sizeof p->line, t);
        if (rc <= 0 || gpe < 0) continue;
        if (sleep < 5) { s5_add(p->line, (int)sizeof p->line, " (not for S5, as Linux)"); continue; }
        if (act) {
            for (int k = 0; k < np; k++) {                               /* its power resources on */
                uint64_t on = 1;
                if (s5_own(a, pw[k], "_STA") && s5_run(a, pw[k], "_STA", 0, 0, &on) > 0 && !on && s5_own(a, pw[k], "_ON_"))
                    s5_run(a, pw[k], "_ON_", 0, 0, 0);
            }
            uint64_t dsw[3] = { 1, 5, 3 }, one = 1;
            int r = s5_own(a, at, "_DSW") ? s5_run(a, at, "_DSW", 3, dsw, 0) : s5_own(a, at, "_PSW") ? s5_run(a, at, "_PSW", 1, &one, 0) : 0;
            if (r < 0) { ksnprintf(t, sizeof t, " (_DSW/_PSW %s: %s)", s5_rc(r), aml_why(a)); s5_add(p->line, (int)sizeof p->line, t); }
        }
        int have = 0;
        for (int k = 0; k < p->nkeep; k++) if (p->keep[k] == gpe) have = 1;
        if (!have && p->nkeep < S5_KEEP_MAX) p->keep[p->nkeep++] = (uint16_t)gpe;
    }
    if (!cards) s5_add(p->line, (int)sizeof p->line, "; no network card that can wake");
}

/* the power-off: everything above, with the machine for real; the session is closed again before it returns */
static void s5_prepare(const volatile uint8_t *facp, struct s5plan *p)
{
    memset(p, 0, sizeof *p);
    p->bios_first = s5_bios_first(facp, &p->order_why);
    if (s5_aml_off()) { strlcpy(p->line, "power: AML: off (power.aml=0): no _TTS, _PTS or _PRW", sizeof p->line); return; }
    struct s5io s;
    memset(&s, 0, sizeof s);
    struct aml_io io = { &s, s5_rd, s5_wr, s5_stall, s5_alloc, s5_release };
    uint64_t t0 = clock_ms();
    struct aml *a = s5_open(facp, &s, &io);
    if (!a) { strlcpy(p->line, "power: AML: no DSDT to read: no _PTS", sizeof p->line); return; }
    struct aml_stats st;
    aml_stats(a, &st);
    ksnprintf(p->line, sizeof p->line, "power: AML: %u tables, %u objects%s", st.tables, st.nodes, st.load_errors ? " (some parts not read)" : "");
    uint64_t five = 5, zero = 0;
    int tts = s5_run(a, 0, "\\_TTS", 1, &five, 0);
    char why[64] = "";
    if (tts < 0) strlcpy(why, aml_why(a), sizeof why);
    s5_cards(a, p, 1);
    int pts = s5_run(a, 0, "\\_PTS", 1, &five, 0);
    aml_stats(a, &st);
    if (pts < 0 && !why[0]) strlcpy(why, aml_why(a), sizeof why);
    uint32_t ops = st.ops, rd = st.reads, wr = st.writes;
    int sst = s5_run(a, 0, "\\_SI_._SST", 1, &zero, 0);
    char t[200];
    ksnprintf(t, sizeof t, "; _TTS(5) %s, _PTS(5) %s (%u opcodes; %u reads, %u writes in all)%s, _SST %s%s%s; wake GPEs kept from _PRW:",
              s5_rc(tts), s5_rc(pts), (unsigned)ops, (unsigned)rd, (unsigned)wr, s.dropped ? ", legacy ports dropped" : "",
              s5_rc(sst), why[0] ? ": " : "", why);
    s5_add(p->line, (int)sizeof p->line, t);
    if (!p->nkeep) s5_add(p->line, (int)sizeof p->line, " none");
    for (int k = 0; k < p->nkeep; k++) { ksnprintf(t, sizeof t, " %02x", p->keep[k]); s5_add(p->line, (int)sizeof p->line, t); }
    ksnprintf(t, sizeof t, " (%u ms)", (unsigned)(clock_ms() - t0));
    s5_add(p->line, (int)sizeof p->line, t);
    aml_close(a);
}

/* the boot check: read-only (top of file) */
static void s5_probe(void *arg)
{
    (void)arg;
    const volatile uint8_t *facp = find_table("FACP");
    if (!facp) return;
    if (s5_aml_off()) { klog(KLOG_INFO, "power: AML: off (power.aml=0)"); return; }
    struct s5plan *p = kmalloc(sizeof *p);
    if (!p) return;
    memset(p, 0, sizeof *p);
    struct s5io s;
    memset(&s, 0, sizeof s);
    s.probe = 1;
    s.mmio_lo = s5_mmio_lo();
    struct aml_io io = { &s, s5_rd, s5_wr, s5_stall, s5_alloc, s5_release };
    uint64_t t0 = clock_ms();
    struct aml *a = s5_open(facp, &s, &io);
    if (!a) { kmfree(p); klog(KLOG_INFO, "power: AML: no DSDT to read: the power-off runs no _PTS"); return; }
    struct aml_stats st;
    aml_stats(a, &st);
    s5_cards(a, p, 0);
    int bios = s5_bios_first(facp, &p->order_why);
    int tts = aml_check(a, 0, "\\_TTS");
    char why[80] = "";
    if (tts < 0) strlcpy(why, aml_why(a), sizeof why);
    int pts = aml_check(a, 0, "\\_PTS");
    if (pts < 0 && !why[0]) strlcpy(why, aml_why(a), sizeof why);
    klog(KLOG_INFO, "power: AML boot check: %u tables, %u objects, %u KB, %u ms%s%s; power-off will run%s%s%s%s%s%s; BIOS's sleep handler %s%s%s%s",
         st.tables, st.nodes, st.arena_kb, (unsigned)(clock_ms() - t0), st.load_errors ? "; not read: " : "",
         st.load_errors ? aml_load_why(a) : "", tts > 0 ? " _TTS(5)" : "", pts > 0 ? " _PTS(5)" : pts < 0 ? " no _PTS" : " nothing (no _PTS)",
         why[0] ? " (not run: " : "", why, why[0] ? ")" : "", p->line,
         bios ? "first" : "second", p->order_why ? " (" : "", p->order_why ? p->order_why : "", p->order_why ? ")" : "");
    aml_close(a);
    kmfree(p);
}
