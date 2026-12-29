// SPDX-License-Identifier: MIT
/* nvdv_look.c -- the first four steps: what the computer and the card say.  Nothing is written here, not to the card,
 * not to its config space, not to a page table: a computer is as it was before. */
#include "nvdv.h"
#include "vga.h"
#include "vfs.h"

static uint64_t rdmsr(uint32_t m)
{
    uint32_t lo, hi;
    __asm__ volatile ("rdmsr" : "=a"(lo), "=d"(hi) : "c"(m));
    return (uint64_t)hi << 32 | lo;
}
static void cpuid(uint32_t f, uint32_t *a, uint32_t *b, uint32_t *c, uint32_t *d)
{
    __asm__ volatile ("cpuid" : "=a"(*a), "=b"(*b), "=c"(*c), "=d"(*d) : "a"(f), "c"(0));
}

/* ------------------------------------------------------------ memory types */
#define MSR_MTRRCAP  0xFE
#define MSR_MTRR0    0x200
#define MSR_FIX64K   0x250
#define MSR_PAT      0x277
#define MSR_MTRRDEF  0x2FF

static uint64_t phys_mask(void)
{
    uint32_t a, b, c, d, bits = 36;
    cpuid(0x80000000u, &a, &b, &c, &d);
    if (a >= 0x80000008u) {
        cpuid(0x80000008u, &a, &b, &c, &d);
        bits = a & 0xFF;
    }
    return bits >= 52 ? 0x000FFFFFFFFFFFFFull : (1ull << bits) - 1;
}

static int have_mtrr(void)
{
    uint32_t a, b, c, d;
    cpuid(1, &a, &b, &c, &d);
    return (d >> 12) & 1;
}

const char *look_name(int t)
{
    switch (t) {
    case MT_UC: return "uncached";
    case MT_WC: return "write-combining";
    case MT_WT: return "write-through";
    case MT_WP: return "write-protected";
    case MT_WB: return "write-back";
    case MT_UCM: return "uncached-";
    case -1: return "not mapped";
    }
    return "?";
}

/* above 1 MiB only (the fixed ranges below it do not matter here) */
int look_mtrr(uint64_t pa)
{
    if (!have_mtrr()) return -1;
    uint64_t def = rdmsr(MSR_MTRRDEF), pm = phys_mask();
    if (!(def & 0x800)) return MT_UC;                       /* MTRRs off: everything is uncached */
    int n = (int)(rdmsr(MSR_MTRRCAP) & 0xFF), t = -1;
    for (int i = 0; i < n; i++) {
        uint64_t b = rdmsr(MSR_MTRR0 + 2u * (uint32_t)i), m = rdmsr(MSR_MTRR0 + 2u * (uint32_t)i + 1);
        if (!(m & 0x800)) continue;
        uint64_t mm = m & pm & ~0xFFFull;
        if ((pa & mm) != (b & mm)) continue;
        int k = (int)(b & 0xFF);
        if (t < 0 || t == k) t = k;
        else if (t == MT_UC || k == MT_UC) t = MT_UC;       /* overlapping ranges: uncached wins, then write-through */
        else t = MT_WT;
    }
    return t < 0 ? (int)(def & 0xFF) : t;
}

/* the page's entry in the kernel's page tables -> its PAT type; -1: not mapped */
static int pat_type(uint64_t pa)
{
    uint64_t cr3;
    __asm__ volatile ("mov %%cr3, %0" : "=r"(cr3));
    const uint64_t *t = (const uint64_t *)(uintptr_t)(cr3 & 0x000FFFFFFFFFF000ull);
    uint64_t e = 0;
    int l = 4;
    for (;; l--) {
        e = t[(pa >> (12 + 9 * (l - 1))) & 511];
        if (!(e & 1)) return -1;
        if (l == 1 || (l <= 3 && (e & 0x80))) break;
        t = (const uint64_t *)(uintptr_t)(e & 0x000FFFFFFFFFF000ull);
    }
    int i = (int)((e >> 3) & 3) | ((e >> (l == 1 ? 7 : 12)) & 1 ? 4 : 0);
    return (int)((rdmsr(MSR_PAT) >> (8 * i)) & 7);
}

int look_type(uint64_t pa)
{
    int p = pat_type(pa), m = look_mtrr(pa);
    if (p < 0 || m < 0) return p == MT_UCM ? MT_UC : p;
    if (p == MT_UC || p == MT_WC) return p;
    if (p == MT_UCM) return m == MT_WC ? MT_WC : MT_UC;
    if (p == MT_WB) return m;
    return m == MT_UC ? MT_UC : m == MT_WB ? p : MT_UC;     /* WT, WP over the rest */
}

/* ------------------------------------------------------------ 1 found */
int look_found(void)
{
    const struct pci_dev *d = 0;
    if (nx.id_vendor) d = pci_find_id(nx.id_vendor, nx.id_device, 0);
    /* an NVIDIA display function (class 03: VGA 0300, or 0302 as a laptop's second chip is); one we know before one we do not */
    for (int i = 0; !nx.id_vendor && i < pci_count(); i++) {
        const struct pci_dev *p = pci_get(i);
        if (!p || p->vendor != 0x10DE || p->class_code != 3) continue;
        if (!d) d = p;
        if (nvcard_find(p->vendor, p->device, p->subsys_vendor, p->subsys_id)) { d = p; break; }
    }
    if (!d) return nx_step_fail(ST_FOUND, "no NVIDIA card among %d PCI functions", pci_count());
    nx.d = d;
    nx.card = nx.id_vendor ? 0 : nvcard_find(d->vendor, d->device, d->subsys_vendor, d->subsys_id);
    NVLOG(KLOG_INFO, "[1 found] %02x:%02x.%u %04x:%04x revision %02x class %02x%02x, of %04x:%04x, interrupt line %u pin %u%s",
          d->bus, d->dev, d->fn, d->vendor, d->device, d->revision, d->class_code, d->subclass, d->subsys_vendor,
          d->subsys_id, d->irq_line, d->irq_pin, nx.id_vendor ? " (in the card's place: nvidia.id)" : "");
    if (nx.card) {
        const struct nvcard *c = nx.card;
        NVLOG(KLOG_INFO, "[1 found] %s (%s%s%s), firmware family %s, sm_%u%s%s%s", c->name, c->chip, c->board ? ", a board of " : "",
              c->board ? c->board : "", nvcard_fam_name(c->fam), c->sm, c->flags & NVC_LAPTOP ? ", a laptop's second graphics chip" : "",
              c->flags & NVC_FRAGILE ? ", its link must not see a recovery" : "", c->flags & NVC_DESK ? "" : c->flags & NVC_KMS ? "; its display engine: nvidia-heads (nvidia-modeset), not nvidia-desk" :
              "; neither nvidia-desk nor nvidia-heads knows its display engine");
    } else if (!nx.id_vendor)
        NVLOG(KLOG_NOTICE, "[1 found] 10de:%04x of %04x:%04x is not among the cards DeviOS knows (docs/nvidia.md): it is looked at, not started",
              d->device, d->subsys_vendor, d->subsys_id);
    uint16_t cmd = pci_read16(d, 4), st = pci_read16(d, 6);
    int pcie = pci_find_cap(d, PCI_CAP_PCIE), msi = pci_find_cap(d, PCI_CAP_MSI), msix = pci_find_cap(d, PCI_CAP_MSIX);
    int pm = pci_find_cap(d, PCI_CAP_PM);
    uint16_t ls = pcie ? pci_read16(d, (uint16_t)(pcie + 0x12)) : 0;
    NVLOG(KLOG_INFO, "[1 found] command %04x status %04x, power %04x, MSI at %02x (%04x), MSI-X at %02x (%04x), PCIe at %02x: x%u "
          "generation %u, control %04x status %04x, ECAM %s", cmd, st, pm ? pci_read16(d, (uint16_t)(pm + 4)) : 0, msi,
          msi ? pci_read16(d, (uint16_t)(msi + 2)) : 0, msix, msix ? pci_read16(d, (uint16_t)(msix + 2)) : 0, pcie,
          (ls >> 4) & 63, ls & 15, pcie ? pci_read16(d, (uint16_t)(pcie + 8)) : 0,
          pcie ? pci_read16(d, (uint16_t)(pcie + 10)) : 0, pci_read32(d, 0x100) + 1 > 1 ? "answers" : "is silent");
    for (uint32_t o = 0x100, i = 0; pcie && o >= 0x100 && i < 64; i++) {
        uint32_t h = pci_read32(d, (uint16_t)o);
        if (!h || h == 0xFFFFFFFFu) break;
        if ((h & 0xFFFF) == 0x15) nx.rebar = (uint16_t)o;
        o = (h >> 20) & 0xFFC;
    }
    if (nx.rebar) NVLOG(KLOG_INFO, "[1 found] the windows can be resized at %03x (they are not)", nx.rebar);
    if (cmd == 0xFFFF) return nx_step_fail(ST_FOUND, "the card does not answer on the bus");
    return 0;
}

/* ------------------------------------------------------------ 2 BARs */
/* Which chip shows the firmware's picture: this card (a desktop card, or a laptop whose switch gives the screen to the NVIDIA
 * chip), or another one (a laptop's own graphics in the processor: then this card only computes, and nothing of it may
 * touch the picture: nv_get_screen_info, nvidia-desk). */
static void pic_owner(uint64_t pic)
{
    const struct pci_dev *d = nx.d, *o = 0;
    int ob = -1;
    nx.pic_here = 0;
    for (int i = 0; i < 6; i++)
        if (!d->bar_io[i] && d->bar_size[i] && pic >= d->bar[i] && pic < d->bar[i] + d->bar_size[i]) nx.pic_here = 1;
    for (int k = 0; !nx.pic_here && !o && k < pci_count(); k++) {
        const struct pci_dev *p = pci_get(k);
        for (int i = 0; p && p != d && i < 6; i++)
            if (!p->bar_io[i] && p->bar_size[i] && pic >= p->bar[i] && pic < p->bar[i] + p->bar_size[i]) { o = p; ob = i; break; }
    }
    if (nx.pic_here)
        NVLOG(KLOG_INFO, "[2 BARs] this card shows the screen%s", nx.card && nx.card->flags & NVC_LAPTOP ? " (the laptop's switch gives it to the NVIDIA chip)" : "");
    else if (o)
        NVLOG(KLOG_INFO, "[2 BARs] the screen is shown by %02x:%02x.%u %04x:%04x (class %02x%02x, its BAR%d): this card only computes and leaves the picture alone",
              o->bus, o->dev, o->fn, o->vendor, o->device, o->class_code, o->subclass, ob);
    else NVLOG(KLOG_INFO, "[2 BARs] the picture lies in no window of a PCI function: this card leaves it alone");
}

int look_bars(void)
{
    const struct pci_dev *d = nx.d;
    int role = 0;
    uint64_t pic = (uint64_t)(uintptr_t)vga_fb();
    nx.bar_regs = nx.bar_fb = nx.bar_imem = -1;
    for (int i = 0; i < 6; i++) {
        if (!d->bar[i] && !d->bar_size[i]) continue;
        const char *r = "ports";
        if (!d->bar_io[i]) {
            /* NVIDIA's order: registers, the window to the card's memory, the window for its page tables */
            if (role == 0) { nx.bar_regs = i; r = "registers"; }
            else if (role == 1) { nx.bar_fb = i; r = "the card's memory"; }
            else if (role == 2) { nx.bar_imem = i; r = "page tables"; }
            else r = "?";
            role++;
        }
        uint64_t a = d->bar[i], n = d->bar_size[i];
        NVLOG(KLOG_INFO, "[2 BARs] BAR%d %s at %llx, %llu %s, %s%s: %s", i, d->bar_io[i] ? "io" : "mem", (unsigned long long)a,
              (unsigned long long)(n >> 20 ? n >> 20 : n), n >> 20 ? "MiB" : "bytes", d->bar_io[i] ? "" : d->bar_64[i] ? "64 bit" : "32 bit",
              !d->bar_io[i] && pic >= a && pic < a + n ? ", the picture lies in it" : "", r);
    }
    NVLOG(KLOG_INFO, "[2 BARs] the picture at %llx, %dx%d, %d pixels a line", (unsigned long long)pic, vga_w, vga_h, vga_fb_pitch());
    pic_owner(pic);
    if (nx.bar_regs < 0 || !d->bar_size[nx.bar_regs]) return nx_step_fail(ST_BARS, "no register window");
    if (!nx.id_vendor && (nx.bar_fb < 0 || nx.bar_imem < 0)) return nx_step_fail(ST_BARS, "a window is missing: the firmware gave it no address");
    return 0;
}

/* ------------------------------------------------------------ 3 memory types */
/* An IOMMU that the firmware left on (Intel VT-d translation or a protected memory region, AMD-Vi) would stand between the card
 * and memory: the card is handed the computer's own addresses (nvdv_mem.c).  Only read: the ACPI table that hwfacts.ko shows,
 * and each unit's status register where the kernel already maps it uncached (else it is not read, and not counted). */
static void look_iommu(void)
{
    static const char *const tab[2] = { "/sys/firmware/acpi/tables/DMAR", "/sys/firmware/acpi/tables/IVRS" };
    int seen = 0;
    nx.iommu_on = 0;
    for (int k = 0; k < 2; k++) {
        uint8_t *t = 0;
        size_t n = 0;
        uint64_t base[8];
        if (vfs_read_all(tab[k], (void **)&t, &n, 65536) || !t) { if (t) kmfree(t); continue; }
        int u = k ? nvc_ivrs_units(t, (uint32_t)n, base, 8) : nvc_dmar_units(t, (uint32_t)n, base, 8);
        kmfree(t);
        seen++;
        for (int i = 0; i < u; i++) {
            int ty = look_type(base[i]);
            if (ty != MT_UC || (base[i] & 0xFFF)) {
                NVLOG(KLOG_INFO, "[3 types] %s unit at %llx: not read (%s for the kernel)", k ? "AMD-Vi" : "VT-d", (unsigned long long)base[i], look_name(ty));
                continue;
            }
            volatile uint32_t *r = (volatile uint32_t *)(uintptr_t)base[i];
            uint32_t a = r[(k ? NVC_AMDVI_CTRL : NVC_VTD_GSTS) / 4], b = k ? 0 : r[NVC_VTD_PMEN / 4];
            if (a == 0xFFFFFFFFu) {                             /* the unit's window is not switched on: nothing answers there */
                NVLOG(KLOG_INFO, "[3 types] %s unit at %llx does not answer: taken as off", k ? "AMD-Vi" : "VT-d", (unsigned long long)base[i]);
                continue;
            }
            int on = k ? (a & 1) : ((a >> 31) & 1) || (b & 1);
            if (on) nx.iommu_on = 1;
            if (k) NVLOG(on ? KLOG_WARN : KLOG_INFO, "[3 types] AMD-Vi unit at %llx: control %08x, %s", (unsigned long long)base[i], a, on ? "ON" : "off");
            else NVLOG(on ? KLOG_WARN : KLOG_INFO, "[3 types] VT-d unit at %llx: status %08x, protected memory %08x, %s", (unsigned long long)base[i], a, b, on ? "ON" : "off");
        }
    }
    if (!seen) NVLOG(KLOG_INFO, "[3 types] no IOMMU table to look at (DMAR, IVRS)");
}

int look_types(void)
{
    const struct pci_dev *d = nx.d;
    if (!have_mtrr()) return nx_step_fail(ST_TYPES, "this processor has no MTRRs");
    uint64_t def = rdmsr(MSR_MTRRDEF), pm = phys_mask();
    int n = (int)(rdmsr(MSR_MTRRCAP) & 0xFF);
    NVLOG(KLOG_INFO, "[3 types] MTRRs %s, default %s, %d ranges; PAT %016llx", def & 0x800 ? "on" : "OFF", look_name((int)(def & 0xFF)), n,
          (unsigned long long)rdmsr(MSR_PAT));
    for (int i = 0; i < n; i++) {
        uint64_t b = rdmsr(MSR_MTRR0 + 2u * (uint32_t)i), m = rdmsr(MSR_MTRR0 + 2u * (uint32_t)i + 1);
        if (!(m & 0x800)) continue;
        uint64_t mm = m & pm & ~0xFFFull;
        NVLOG(KLOG_INFO, "[3 types] MTRR %d: %llx to %llx %s", i, (unsigned long long)(b & mm), (unsigned long long)((b & mm) | (pm & ~mm)),
              look_name((int)(b & 0xFF)));
    }
    int bars[3] = { nx.bar_regs, nx.bar_fb, nx.bar_imem }, bad = 0;
    for (int i = 0; i < 3; i++) {
        if (bars[i] < 0) continue;
        uint64_t a = d->bar[bars[i]], e = a + d->bar_size[bars[i]] - 1;
        int m0 = look_mtrr(a), m1 = look_mtrr(e), k0 = look_type(a), k1 = look_type(e);
        NVLOG(KLOG_INFO, "[3 types] BAR%d: MTRRs say %s (its end %s), the kernel's own mapping is %s (its end %s)", bars[i],
              look_name(m0), look_name(m1), look_name(k0), look_name(k1));
        if (m0 != MT_UC || m1 != MT_UC) bad++;
    }
    /* a program's mapping is normal memory (write-back) or write-combining, nothing else: registers in it are uncached
     * only through the MTRRs (vm.c, mm_insert_pages) */
    NVLOG(bad ? KLOG_WARN : KLOG_INFO, "[3 types] registers mapped into a program would be %s", bad
          ? "WRONG: the MTRRs do not make every window uncached, the one line in mm_insert_pages is needed" : "uncached, as they have to be");
    look_iommu();
    return 0;
}

/* ------------------------------------------------------------ 4 the chip */
#define NV_PMC_BOOT_0   0x00000000
#define NV_PMC_BOOT_42  0x00000A00
int look_chip(void)
{
    const struct pci_dev *d = nx.d;
    uint64_t a = d->bar[nx.bar_regs];
    /* asleep (D1 to D3hot) a card answers no read of its windows: such a read is an Unsupported Request, the very error that cuts
     * a laptop's card off (NVC_FRAGILE).  DeviOS never puts it to sleep and does not wake it either. */
    int pm = pci_find_cap(d, PCI_CAP_PM);
    if (pm && (pci_read16(d, (uint16_t)(pm + 4)) & 3))
        return nx_step_fail(ST_CHIP, "the card is in power state D%u: its registers are not read, the screen stays the firmware's picture", pci_read16(d, (uint16_t)(pm + 4)) & 3);
    /* A laptop's second chip: the firmware leaves its windows switched off (it shows no picture).  The look switches nothing on;
     * step 8 does (as Linux's pci_enable_device would), and the core reads the chip's identity itself. */
    if (!(pci_read16(d, 4) & 2)) {
        if (!nx.card || !(nx.card->flags & NVC_LAPTOP) || nx.pic_here)
            return nx_step_fail(ST_CHIP, "the card's memory windows are switched off (command %04x)", pci_read16(d, 4));
        NVLOG(KLOG_INFO, "[4 chip] the firmware left the windows of this second chip switched off (command %04x): its registers are first read at step 8, which switches them on",
              pci_read16(d, 4));
        return 0;
    }
    int t = look_type(a);
    if (t != MT_UC) return nx_step_fail(ST_CHIP, "the registers at %llx are %s for the kernel: not read", (unsigned long long)a, look_name(t));
    volatile uint32_t *r = (volatile uint32_t *)(uintptr_t)a;
    uint64_t t0 = clock_ns();
    nx.boot0 = r[NV_PMC_BOOT_0 / 4];
    uint64_t t1 = clock_ns();
    if (nx.boot0 == 0xFFFFFFFFu) return nx_step_fail(ST_CHIP, "the registers read ffffffff: the card is not there or is asleep");
    if (nx.id_vendor) {
        NVLOG(KLOG_INFO, "[4 chip] register 0 reads %08x in %llu ns (in the card's place)", nx.boot0, (unsigned long long)(t1 - t0));
        return 0;
    }
    nx.boot42 = r[NV_PMC_BOOT_42 / 4];
    uint32_t arch = (nx.boot42 >> 24) & 0x3F, impl = (nx.boot42 >> 20) & 0xF;
    NVLOG(KLOG_INFO, "[4 chip] BOOT_0 %08x BOOT_42 %08x: architecture %02x, chip %x, revision %x.%x; a read takes %llu ns", nx.boot0, nx.boot42,
          arch, impl, (nx.boot42 >> 16) & 0xF, (nx.boot42 >> 12) & 0xF, (unsigned long long)(t1 - t0));
    if ((nx.boot42 & 0xFFFF0000u) == 0xBADF0000u) return nx_step_fail(ST_CHIP, "the card refuses its registers (%08x)", nx.boot42);
    return 0;
}

/* ------------------------------------------------------------ before step 5 */
int look_may_start(void)
{
    if (nx.id_vendor) return 0;                                 /* a guest's stand-in: the tests of the layer */
    if (!nx.card)
        return nx_step_fail(ST_FIRMWARE, "10de:%04x of %04x:%04x is not among the cards DeviOS knows (docs/nvidia.md): not started, the screen stays the firmware's picture",
                            nx.d->device, nx.d->subsys_vendor, nx.d->subsys_id);
    if (nx.iommu_on)
        return nx_step_fail(ST_FIRMWARE, "the firmware left an IOMMU on (step 3): the card would not reach memory; not started (its setup: the DMA protection before the start off, or VT-d/IOMMU off)");
    return 0;
}
