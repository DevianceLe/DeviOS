/* pci.c -- PCI enumeration, configuration space, BAR mapping
 * (pci.h), and /proc/pci (lspci: user/sys/lspci.c).
 *
 * Config space: ports 0xCF8/0xCFC for offsets below 256, the ACPI MCFG's
 * ECAM window for the extended space (checked against 0xCF8 before use).
 * pci_scan walks bus 0 and every bus behind a PCI-to-PCI bridge, sizes the
 * BARs (decoding off while it does), and logs one line per function:
 *   "pci: 00:03.0 8086:100e class 0200"         (lspci has the names)
 * It is idempotent: the first call scans, later calls return the count. */
#include "pci.h"
#include "usb.h"
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "io.h"
#include "ptext.h"

#define PCI_MAX 96
static struct pci_dev devs[PCI_MAX];
static int ndev, scanned;
static volatile uint8_t *ecam;
static uint8_t ecam_b0, ecam_b1;
static uint64_t ecam_phys;

/* ------------------------------------------------------------ config space */
static uint32_t cf8(uint8_t b, uint8_t d, uint8_t f, uint16_t off)
{
    return 0x80000000u | (uint32_t)b << 16 | (uint32_t)(d & 31) << 11 | (uint32_t)(f & 7) << 8 | (off & 0xFC);
}

static volatile uint8_t *ecam_at(uint8_t b, uint8_t d, uint8_t f, uint16_t off)
{
    if (!ecam || b < ecam_b0 || b > ecam_b1 || off >= 4096) return 0;
    return ecam + ((uint64_t)(b - ecam_b0) << 20 | (uint64_t)(d & 31) << 15 | (uint64_t)(f & 7) << 12 | off);
}

static uint32_t rd32(uint8_t b, uint8_t d, uint8_t f, uint16_t off)
{
    if (off >= 256) {
        volatile uint8_t *p = ecam_at(b, d, f, off & ~3);
        return p ? *(volatile uint32_t *)p : 0xFFFFFFFFu;
    }
    outl(0xCF8, cf8(b, d, f, off));
    return inl(0xCFC);
}

static void wr32(uint8_t b, uint8_t d, uint8_t f, uint16_t off, uint32_t v)
{
    if (off >= 256) {
        volatile uint8_t *p = ecam_at(b, d, f, off & ~3);
        if (p) *(volatile uint32_t *)p = v;
        return;
    }
    outl(0xCF8, cf8(b, d, f, off));
    outl(0xCFC, v);
}

uint32_t pci_read32(const struct pci_dev *d, uint16_t off) { return rd32(d->bus, d->dev, d->fn, off); }
uint16_t pci_read16(const struct pci_dev *d, uint16_t off)
{
    return (uint16_t)(pci_read32(d, off & ~3) >> ((off & 2) * 8));
}
uint8_t pci_read8(const struct pci_dev *d, uint16_t off)
{
    return (uint8_t)(pci_read32(d, off & ~3) >> ((off & 3) * 8));
}
void pci_write32(const struct pci_dev *d, uint16_t off, uint32_t v) { wr32(d->bus, d->dev, d->fn, off, v); }
void pci_write16(const struct pci_dev *d, uint16_t off, uint16_t v)
{
    if (off >= 256) {
        volatile uint8_t *p = ecam_at(d->bus, d->dev, d->fn, off);
        if (p) *(volatile uint16_t *)p = v;
        return;
    }
    outl(0xCF8, cf8(d->bus, d->dev, d->fn, off));
    outw((uint16_t)(0xCFC + (off & 2)), v);
}
void pci_write8(const struct pci_dev *d, uint16_t off, uint8_t v)
{
    if (off >= 256) {
        volatile uint8_t *p = ecam_at(d->bus, d->dev, d->fn, off);
        if (p) *p = v;
        return;
    }
    outl(0xCF8, cf8(d->bus, d->dev, d->fn, off));
    outb((uint16_t)(0xCFC + (off & 3)), v);
}

/* ------------------------------------------------------------------ ACPI */
static int sig_eq(const volatile uint8_t *p, const char *s, int n)
{
    for (int i = 0; i < n; i++) if (p[i] != (uint8_t)s[i]) return 0;
    return 1;
}
static uint32_t le32v(const volatile uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t le64v(const volatile uint8_t *p) { return le32v(p) | (uint64_t)le32v(p + 4) << 32; }

static const volatile uint8_t *rsdp_find(uint32_t from, uint32_t to)
{
    for (uint32_t a = from; a + 20 <= to; a += 16) {
        const volatile uint8_t *p = (const volatile uint8_t *)(uintptr_t)a;
        if (!sig_eq(p, "RSD PTR ", 8)) continue;
        uint8_t s = 0;
        for (int i = 0; i < 20; i++) s = (uint8_t)(s + p[i]);
        if (!s) return p;
    }
    return 0;
}

/* The MCFG table, or 0. */
static const volatile uint8_t *mcfg_find(void)
{
    uint32_t ebda = (uint32_t)*(const volatile uint16_t *)(uintptr_t)0x40E << 4;
    const volatile uint8_t *rsdp = 0;
    if (ebda >= 0x80000 && ebda < 0xA0000) rsdp = rsdp_find(ebda, ebda + 1024);
    if (!rsdp) rsdp = rsdp_find(0xE0000, 0x100000);
    if (!rsdp) return 0;
    uint64_t x = rsdp[15] >= 2 ? le64v(rsdp + 24) : 0;
    int wide = x && x < 0x100000000ull && sig_eq((const volatile uint8_t *)(uintptr_t)x, "XSDT", 4);
    const volatile uint8_t *t = wide ? (const volatile uint8_t *)(uintptr_t)x
                                     : (const volatile uint8_t *)(uintptr_t)le32v(rsdp + 16);
    if (!t || (!wide && !sig_eq(t, "RSDT", 4))) return 0;
    uint32_t len = le32v(t + 4), step = wide ? 8 : 4;
    for (uint32_t o = 36; o + step <= len && o < 4096; o += step) {
        uint64_t a = wide ? le64v(t + o) : le32v(t + o);
        if (!a || a >= 0x100000000ull) continue;
        const volatile uint8_t *h = (const volatile uint8_t *)(uintptr_t)a;
        if (sig_eq(h, "MCFG", 4)) return h;
    }
    return 0;
}

static void ecam_init(void)
{
    const volatile uint8_t *m = mcfg_find();
    if (!m) { klog(KLOG_INFO, "pci: no MCFG, config space through 0xCF8 only"); return; }
    uint32_t len = le32v(m + 4);
    for (uint32_t o = 44; o + 16 <= len; o += 16) {
        uint64_t base = le64v(m + o);
        uint16_t seg = (uint16_t)(m[o + 8] | m[o + 9] << 8);
        uint8_t b0 = m[o + 10], b1 = m[o + 11];
        if (seg != 0 || b1 < b0) continue;
        uint64_t phys = base + ((uint64_t)b0 << 20);
        if (mem_map_mmio(phys, (uint64_t)(b1 - b0 + 1) << 20) < 0) {
            klog(KLOG_WARN, "pci: ECAM at 0x%llx could not be mapped", (unsigned long long)phys);
            return;
        }
        ecam = (volatile uint8_t *)(uintptr_t)phys;
        ecam_b0 = b0; ecam_b1 = b1; ecam_phys = phys;
        /* trust it only if it agrees with 0xCF8 on the host bridge */
        uint32_t a = *(volatile uint32_t *)ecam_at(0, 0, 0, 0);
        outl(0xCF8, cf8(0, 0, 0, 0));
        uint32_t b = inl(0xCFC);
        if (a != b) {
            klog(KLOG_WARN, "pci: ECAM at 0x%llx reads %08x, 0xCF8 %08x: not used", (unsigned long long)phys, a, b);
            ecam = 0;
            return;
        }
        klog(KLOG_INFO, "pci: ECAM at 0x%llx buses %u-%u", (unsigned long long)phys, b0, b1);
        return;
    }
}

uint64_t pci_ecam_base(void) { return ecam ? ecam_phys : 0; }

/* internal (usb.h): a config dword read through ECAM even below 256
 * (the self-test compares it with 0xCF8); all ones without ECAM. */
uint32_t pci_ecam_read32(const struct pci_dev *d, uint16_t off)
{
    volatile uint8_t *p = ecam_at(d->bus, d->dev, d->fn, off & ~3);
    return p ? *(volatile uint32_t *)p : 0xFFFFFFFFu;
}

/* ------------------------------------------------------------------ scan */
static void size_bars(struct pci_dev *p)
{
    int nbar = (p->header_type & 0x7F) == 0 ? 6 : (p->header_type & 0x7F) == 1 ? 2 : 0;
    if (!nbar) return;
    uint16_t cmd = pci_read16(p, 0x04);
    pci_write16(p, 0x04, (uint16_t)(cmd & ~(PCI_EN_IO | PCI_EN_MEM)));
    for (int i = 0; i < nbar; i++) {
        uint16_t off = (uint16_t)(0x10 + 4 * i);
        uint32_t orig = pci_read32(p, off);
        pci_write32(p, off, 0xFFFFFFFFu);
        uint32_t m = pci_read32(p, off);
        pci_write32(p, off, orig);
        if (orig & 1) {                         /* I/O */
            uint32_t mask = m & 0xFFFFFFFCu;
            if (!mask) continue;
            if (!(mask & 0xFFFF0000u)) mask |= 0xFFFF0000u;
            p->bar[i] = orig & 0xFFFFFFFCu;
            p->bar_size[i] = (uint32_t)(~mask + 1);
            p->bar_io[i] = 1;
        } else if (((orig >> 1) & 3) == 2 && i + 1 < nbar) {   /* 64-bit memory */
            uint32_t hi = pci_read32(p, (uint16_t)(off + 4));
            pci_write32(p, (uint16_t)(off + 4), 0xFFFFFFFFu);
            uint32_t mh = pci_read32(p, (uint16_t)(off + 4));
            pci_write32(p, (uint16_t)(off + 4), hi);
            uint64_t mask = ((uint64_t)mh << 32 | m) & ~(uint64_t)0xF;
            if (mask) {
                p->bar[i] = ((uint64_t)hi << 32 | orig) & ~(uint64_t)0xF;
                p->bar_size[i] = ~mask + 1;
                p->bar_64[i] = 1;
            }
            i++;
        } else {
            uint32_t mask = m & 0xFFFFFFF0u;
            if (!mask) continue;
            p->bar[i] = orig & 0xFFFFFFF0u;
            p->bar_size[i] = (uint32_t)(~mask + 1);
        }
    }
    pci_write16(p, 0x04, cmd);
}

static uint8_t bus_seen[32];

static void scan_bus(uint8_t bus, int depth)
{
    if (bus_seen[bus >> 3] & (1 << (bus & 7))) return;
    bus_seen[bus >> 3] |= (uint8_t)(1 << (bus & 7));
    for (uint8_t dv = 0; dv < 32; dv++) {
        if ((rd32(bus, dv, 0, 0) & 0xFFFF) == 0xFFFF) continue;
        int nf = (rd32(bus, dv, 0, 0x0C) >> 16) & 0x80 ? 8 : 1;
        for (uint8_t fn = 0; fn < nf; fn++) {
            uint32_t id = rd32(bus, dv, fn, 0);
            if ((id & 0xFFFF) == 0xFFFF || ndev >= PCI_MAX) continue;
            struct pci_dev *p = &devs[ndev++];
            memset(p, 0, sizeof *p);
            p->bus = bus; p->dev = dv; p->fn = fn;
            p->vendor = (uint16_t)id; p->device = (uint16_t)(id >> 16);
            uint32_t cr = rd32(bus, dv, fn, 0x08);
            p->revision = (uint8_t)cr; p->prog_if = (uint8_t)(cr >> 8);
            p->subclass = (uint8_t)(cr >> 16); p->class_code = (uint8_t)(cr >> 24);
            p->header_type = (uint8_t)(rd32(bus, dv, fn, 0x0C) >> 16);
            uint32_t il = rd32(bus, dv, fn, 0x3C);
            p->irq_line = (uint8_t)il; p->irq_pin = (uint8_t)(il >> 8);
            if ((p->header_type & 0x7F) == 0) {
                uint32_t ss = rd32(bus, dv, fn, 0x2C);
                p->subsys_vendor = (uint16_t)ss; p->subsys_id = (uint16_t)(ss >> 16);
            }
            size_bars(p);
            klog(KLOG_INFO, "pci: %02x:%02x.%u %04x:%04x class %02x%02x", p->bus, p->dev, p->fn, p->vendor, p->device,
                 p->class_code, p->subclass);
            if ((p->header_type & 0x7F) == 1 && depth < 16) {
                uint8_t sec = (uint8_t)(rd32(bus, dv, fn, 0x18) >> 8);
                if (sec > bus) scan_bus(sec, depth + 1);
            }
        }
    }
}

/* ------------------------------------------------------------------ /proc/pci (ptext.h) */
/* one line a function: where, ids, class, subclass, interface, revision, header, IRQ line and pin, subsystem, then
 * " BAR:address:size:FLAGS" a BAR (i: I/O, w: 64-bit) */
static void pci_text(struct ptext *t)
{
    for (int i = 0; i < ndev; i++) {
        const struct pci_dev *d = &devs[i];
        ptext_printf(t, "%02x:%02x.%u %04x:%04x %02x %02x %02x %02x %02x %u %u %04x:%04x", d->bus, d->dev, d->fn, d->vendor,
                     d->device, d->class_code, d->subclass, d->prog_if, d->revision, d->header_type, d->irq_line, d->irq_pin,
                     d->subsys_vendor, d->subsys_id);
        for (int b = 0; b < 6; b++)
            if (d->bar_size[b])
                ptext_printf(t, " %d:%llx:%llx:%s%s", b, (unsigned long long)d->bar[b], (unsigned long long)d->bar_size[b],
                             d->bar_io[b] ? "i" : "", d->bar_64[b] ? "w" : "");
        ptext_printf(t, "\n");
    }
}
/* "INDEX OFFSET": a dword of the configuration space of line INDEX of the file (from 0), all of it hexadecimal */
static int pci_cmd(struct ptext *t, char *line)
{
    char *w[2];
    ptext_words(line, w, 2);
    const struct pci_dev *d = pci_get((int)kstrtoul(w[0], 0, 16));
    if (!d) return -ENODEV;
    ptext_printf(t, "%x\n", pci_read32(d, (uint16_t)(kstrtoul(w[1], 0, 16) & 0xFFC)));
    return 0;
}
static struct ptext_file pci_file = { .path = "/proc/pci", .text = pci_text, .cmd = pci_cmd };

int pci_scan(void)
{
    if (scanned) return ndev;
    scanned = 1;
    uint64_t t0 = clock_us();
    ecam_init();
    scan_bus(0, 0);
    klog(KLOG_INFO, "pci: %d functions, scan took %u us", ndev, (unsigned)(clock_us() - t0));
    ptext_add(&pci_file, 0);
    return ndev;
}

int pci_count(void) { return ndev; }
const struct pci_dev *pci_get(int i) { return i >= 0 && i < ndev ? &devs[i] : 0; }

const struct pci_dev *pci_find_id(uint16_t vendor, uint16_t device, int index)
{
    for (int i = 0; i < ndev; i++)
        if (devs[i].vendor == vendor && devs[i].device == device && index-- == 0) return &devs[i];
    return 0;
}

const struct pci_dev *pci_find_class(uint8_t cls, uint8_t sub, int prog_if, int index)
{
    for (int i = 0; i < ndev; i++)
        if (devs[i].class_code == cls && devs[i].subclass == sub &&
            (prog_if < 0 || devs[i].prog_if == prog_if) && index-- == 0) return &devs[i];
    return 0;
}

void pci_enable(const struct pci_dev *d, uint32_t what)
{
    uint16_t c = pci_read16(d, 0x04);
    pci_write16(d, 0x04, (uint16_t)(c | (what & 7)));
}

volatile void *pci_map_bar(const struct pci_dev *d, int bar)
{
    if (bar < 0 || bar > 5 || d->bar_io[bar] || !d->bar[bar] || !d->bar_size[bar]) return 0;
    if (mem_map_mmio(d->bar[bar], d->bar_size[bar]) < 0) return 0;
    return (volatile void *)(uintptr_t)d->bar[bar];
}

int pci_find_cap(const struct pci_dev *d, uint8_t id)
{
    if (!(pci_read16(d, 0x06) & 0x10)) return 0;
    int off = pci_read8(d, (d->header_type & 0x7F) == 2 ? 0x14 : 0x34) & 0xFC;
    for (int n = 0; off >= 0x40 && n < 48; n++) {
        if (pci_read8(d, (uint16_t)off) == id) return off;
        off = pci_read8(d, (uint16_t)(off + 1)) & 0xFC;
    }
    return 0;
}

