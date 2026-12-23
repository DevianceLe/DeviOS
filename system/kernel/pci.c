/* pci.c -- PCI enumeration, configuration space, BAR mapping
 * (pci.h), and the lspci command.
 *
 * Config space: ports 0xCF8/0xCFC for offsets below 256, the ACPI MCFG's
 * ECAM window for the extended space (checked against 0xCF8 before use).
 * pci_scan walks bus 0 and every bus behind a PCI-to-PCI bridge, sizes the
 * BARs (decoding off while it does), and logs one line per function:
 *   "pci: 00:03.0 8086:100e Ethernet controller"
 * It is idempotent: the first call scans, later calls return the count. */
#include "pci.h"
#include "usb.h"
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "proc.h"
#include "io.h"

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

/* all ones without ECAM. */
uint32_t pci_ecam_read32(const struct pci_dev *d, uint16_t off)
{
    volatile uint8_t *p = ecam_at(d->bus, d->dev, d->fn, off & ~3);
    return p ? *(volatile uint32_t *)p : 0xFFFFFFFFu;
}

/* ----------------------------------------------------------------- names */
static const struct { uint16_t cs; uint8_t pi; const char *name; } cnames[] = {
    { 0x0000, 0xFF, "Non-VGA unclassified device" }, { 0x0001, 0xFF, "VGA compatible unclassified device" },
    { 0x0100, 0xFF, "SCSI storage controller" }, { 0x0101, 0xFF, "IDE interface" },
    { 0x0104, 0xFF, "RAID bus controller" }, { 0x0105, 0xFF, "ATA controller" },
    { 0x0106, 0xFF, "SATA controller" }, { 0x0107, 0xFF, "Serial Attached SCSI controller" },
    { 0x0108, 0xFF, "Non-Volatile memory controller" }, { 0x0180, 0xFF, "Mass storage controller" },
    { 0x0200, 0xFF, "Ethernet controller" }, { 0x0280, 0xFF, "Network controller" },
    { 0x0300, 0xFF, "VGA compatible controller" }, { 0x0302, 0xFF, "3D controller" },
    { 0x0380, 0xFF, "Display controller" }, { 0x0401, 0xFF, "Multimedia audio controller" },
    { 0x0403, 0xFF, "Audio device" }, { 0x0480, 0xFF, "Multimedia controller" },
    { 0x0500, 0xFF, "RAM memory" }, { 0x0580, 0xFF, "Memory controller" },
    { 0x0600, 0xFF, "Host bridge" }, { 0x0601, 0xFF, "ISA bridge" }, { 0x0604, 0xFF, "PCI bridge" },
    { 0x0680, 0xFF, "Bridge" }, { 0x0700, 0xFF, "Serial controller" },
    { 0x0780, 0xFF, "Communication controller" }, { 0x0805, 0xFF, "SD Host controller" },
    { 0x0806, 0xFF, "IOMMU" }, { 0x0880, 0xFF, "System peripheral" }, { 0x0c00, 0xFF, "FireWire (IEEE 1394)" },
    { 0x0c03, 0x00, "USB controller" }, { 0x0c03, 0xFF, "USB controller" }, { 0x0c05, 0xFF, "SMBus" },
    { 0x0c80, 0xFF, "Serial bus controller" }, { 0x0d11, 0xFF, "Bluetooth" },
    { 0x1080, 0xFF, "Encryption controller" }, { 0x1101, 0xFF, "Signal processing controller" },
    { 0x1180, 0xFF, "Signal processing controller" }, { 0x1300, 0xFF, "Non-Essential Instrumentation" },
};
static const char *const classes[] = {
    "Unclassified device", "Mass storage controller", "Network controller", "Display controller",
    "Multimedia controller", "Memory controller", "Bridge", "Communication controller",
    "Generic system peripheral", "Input device controller", "Docking station", "Processor",
    "Serial bus controller", "Wireless controller", "Intelligent controller",
    "Satellite communications controller", "Encryption controller", "Signal processing controller",
};

static const char *class_name(uint8_t c, uint8_t s)
{
    uint16_t cs = (uint16_t)(c << 8 | s);
    for (size_t i = 0; i < KARRAY_SIZE(cnames); i++)
        if (cnames[i].cs == cs) return cnames[i].name;
    return c < KARRAY_SIZE(classes) ? classes[c] : "Unassigned class";
}

static const struct { uint16_t v; const char *name; } vnames[] = {
    { 0x8086, "Intel Corporation" }, { 0x1022, "Advanced Micro Devices, Inc. [AMD]" },
    { 0x1002, "Advanced Micro Devices, Inc. [AMD/ATI]" }, { 0x10ec, "Realtek Semiconductor Co., Ltd." },
    { 0x1b36, "Red Hat, Inc." }, { 0x1af4, "Red Hat, Inc." }, { 0x1234, "QEMU" },
    { 0x1033, "NEC Corporation" }, { 0x168c, "Qualcomm Atheros" }, { 0x10de, "NVIDIA Corporation" },
    { 0x1912, "Renesas Technology Corp." }, { 0x1b21, "ASMedia Technology Inc." },
};
static const struct { uint16_t v, d; const char *name; } dnames[] = {
    { 0x8086, 0x100e, "82540EM Gigabit Ethernet Controller" }, { 0x8086, 0x10d3, "82574L Gigabit Network Connection" },
    { 0x8086, 0x1237, "440FX - 82441FX PMC [Natoma]" }, { 0x8086, 0x7000, "82371SB PIIX3 ISA [Natoma/Triton II]" },
    { 0x8086, 0x7010, "82371SB PIIX3 IDE [Natoma/Triton II]" }, { 0x8086, 0x7113, "82371AB/EB/MB PIIX4 ACPI" },
    { 0x8086, 0x29c0, "82G33/G31/P35/P31 Express DRAM Controller" }, { 0x8086, 0x2918, "82801IB (ICH9) LPC Interface Controller" },
    { 0x8086, 0x2922, "82801IR/IO/IH (ICH9R/DO/DH) 6 port SATA Controller [AHCI mode]" },
    { 0x8086, 0x2930, "82801I (ICH9 Family) SMBus Controller" }, { 0x8086, 0x2668, "82801FB/FBM/FR/FW/FRW (ICH6 Family) High Definition Audio Controller" },
    { 0x8086, 0x293e, "82801I (ICH9 Family) HD Audio Controller" },
    { 0x1234, 0x1111, "QEMU Standard VGA" }, { 0x1b36, 0x000d, "QEMU XHCI Host Controller" },
    { 0x1b36, 0x000c, "QEMU PCIe Root port" }, { 0x1033, 0x0194, "uPD720200 USB 3.0 Host Controller" },
    { 0x10ec, 0x8136, "RTL810xE PCI Express Fast Ethernet controller" },
    { 0x1022, 0x15e0, "Raven USB 3.1" }, { 0x1022, 0x15e1, "Raven USB 3.1" },
    { 0x1022, 0x7901, "FCH SATA Controller [AHCI mode]" }, { 0x1022, 0x15e3, "Family 17h (Models 10h-1fh) HD Audio Controller" },
    { 0x1002, 0x15dd, "Raven Ridge [Radeon Vega Series / Radeon Vega Mobile Series]" },
    { 0x168c, 0x0042, "QCA9377 802.11ac Wireless Network Adapter" },
};

static const char *vendor_name(uint16_t v)
{
    for (size_t i = 0; i < KARRAY_SIZE(vnames); i++) if (vnames[i].v == v) return vnames[i].name;
    return 0;
}
static const char *device_name(uint16_t v, uint16_t d)
{
    for (size_t i = 0; i < KARRAY_SIZE(dnames); i++) if (dnames[i].v == v && dnames[i].d == d) return dnames[i].name;
    return 0;
}

int pci_describe(const struct pci_dev *d, char *buf, size_t cap)
{
    return ksnprintf(buf, cap, "%02x:%02x.%u %04x:%04x %s", d->bus, d->dev, d->fn, d->vendor, d->device,
                     class_name(d->class_code, d->subclass));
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
            char line[96];
            pci_describe(p, line, sizeof line);
            klog(KLOG_INFO, "pci: %s", line);
            if ((p->header_type & 0x7F) == 1 && depth < 16) {
                uint8_t sec = (uint8_t)(rd32(bus, dv, fn, 0x18) >> 8);
                if (sec > bus) scan_bus(sec, depth + 1);
            }
        }
    }
}

int pci_scan(void)
{
    if (scanned) return ndev;
    scanned = 1;
    uint64_t t0 = clock_us();
    ecam_init();
    scan_bus(0, 0);
    klog(KLOG_INFO, "pci: %d functions, scan took %u us", ndev, (unsigned)(clock_us() - t0));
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

int pci_find_ext_cap(const struct pci_dev *d, uint16_t id)
{
    if (!ecam_at(d->bus, d->dev, d->fn, 0x100)) return 0;
    int off = 0x100;
    for (int n = 0; off >= 0x100 && n < 96; n++) {
        uint32_t h = pci_read32(d, (uint16_t)off);
        if (h == 0 || h == 0xFFFFFFFFu) return 0;
        if ((h & 0xFFFF) == id) return off;
        off = (int)(h >> 20) & 0xFFC;
    }
    return 0;
}

/* ------------------------------------------------------------------ lspci */
static const char *cap_name(uint8_t id)
{
    switch (id) {
    case 0x01: return "Power Management";
    case 0x05: return "MSI";
    case 0x09: return "Vendor Specific Information";
    case 0x0d: return "Subsystem";
    case 0x10: return "Express";
    case 0x11: return "MSI-X";
    case 0x12: return "SATA HBA";
    case 0x13: return "PCI Advanced Features";
    default: return "Capability";
    }
}

static void fmt_size(char *b, size_t cap, uint64_t s)
{
    if (s >= (1ull << 30) && !(s & ((1ull << 30) - 1))) ksnprintf(b, cap, "%lluG", (unsigned long long)(s >> 30));
    else if (s >= (1u << 20) && !(s & ((1u << 20) - 1))) ksnprintf(b, cap, "%lluM", (unsigned long long)(s >> 20));
    else if (s >= 1024 && !(s & 1023)) ksnprintf(b, cap, "%lluK", (unsigned long long)(s >> 10));
    else ksnprintf(b, cap, "%llu", (unsigned long long)s);
}

void pci_lspci(int flags, void (*out)(const char *line, void *ctx), void *ctx)
{
    char l[192], sz[16];
    pci_scan();
    for (int i = 0; i < ndev; i++) {
        const struct pci_dev *d = &devs[i];
        int n = ksnprintf(l, sizeof l, "%02x:%02x.%u ", d->bus, d->dev, d->fn);
        if (flags & LSPCI_NUMERIC && !(flags & LSPCI_NAMES)) {
            n += ksnprintf(l + n, sizeof l - n, "%02x%02x: %04x:%04x", d->class_code, d->subclass, d->vendor, d->device);
        } else {
            const char *vn = vendor_name(d->vendor), *dn = device_name(d->vendor, d->device);
            n += ksnprintf(l + n, sizeof l - n, "%s", class_name(d->class_code, d->subclass));
            if (flags & LSPCI_NUMERIC) n += ksnprintf(l + n, sizeof l - n, " [%02x%02x]", d->class_code, d->subclass);
            if (vn) n += ksnprintf(l + n, sizeof l - n, ": %s ", vn);
            else n += ksnprintf(l + n, sizeof l - n, ": Vendor %04x ", d->vendor);
            if (dn) n += ksnprintf(l + n, sizeof l - n, "%s", dn);
            else n += ksnprintf(l + n, sizeof l - n, "Device %04x", d->device);
            n += ksnprintf(l + n, sizeof l - n, " [%04x:%04x]", d->vendor, d->device);
        }
        if (d->revision) n += ksnprintf(l + n, sizeof l - n, " (rev %02x)", d->revision);
        if (d->prog_if && (flags & LSPCI_NUMERIC)) ksnprintf(l + n, sizeof l - n, " (prog-if %02x)", d->prog_if);
        out(l, ctx);
        if (!(flags & LSPCI_VERBOSE)) continue;
        if (d->subsys_vendor) {
            ksnprintf(l, sizeof l, "\tSubsystem: %04x:%04x", d->subsys_vendor, d->subsys_id);
            out(l, ctx);
        }
        uint16_t cmd = pci_read16(d, 0x04);
        n = ksnprintf(l, sizeof l, "\tFlags: %s", cmd & PCI_EN_MASTER ? "bus master" : "no bus master");
        if (d->irq_pin) ksnprintf(l + n, sizeof l - n, ", IRQ %u", d->irq_line);
        out(l, ctx);
        for (int b = 0; b < 6; b++) {
            if (!d->bar_size[b]) continue;
            fmt_size(sz, sizeof sz, d->bar_size[b]);
            if (d->bar_io[b])
                ksnprintf(l, sizeof l, "\tRegion %d: I/O ports at %04llx [size=%s]", b, (unsigned long long)d->bar[b], sz);
            else
                ksnprintf(l, sizeof l, "\tRegion %d: Memory at %08llx (%s-bit, %sprefetchable) [size=%s]", b,
                          (unsigned long long)d->bar[b], d->bar_64[b] ? "64" : "32",
                          pci_read32(d, (uint16_t)(0x10 + 4 * b)) & 8 ? "" : "non-", sz);
            out(l, ctx);
        }
        if ((d->header_type & 0x7F) == 1) {
            uint32_t r = pci_read32(d, 0x18);
            ksnprintf(l, sizeof l, "\tBus: primary=%02x, secondary=%02x, subordinate=%02x",
                      r & 0xFF, (r >> 8) & 0xFF, (r >> 16) & 0xFF);
            out(l, ctx);
        }
        if (pci_read16(d, 0x06) & 0x10) {
            int off = pci_read8(d, 0x34) & 0xFC;
            for (int k = 0; off >= 0x40 && k < 48; k++) {
                uint8_t id = pci_read8(d, (uint16_t)off);
                ksnprintf(l, sizeof l, "\tCapabilities: [%02x] %s (%02x)", off, cap_name(id), id);
                out(l, ctx);
                off = pci_read8(d, (uint16_t)(off + 1)) & 0xFC;
            }
        }
        if (ecam_at(d->bus, d->dev, d->fn, 0x100)) {
            int off = 0x100;
            for (int k = 0; off >= 0x100 && k < 96; k++) {
                uint32_t h = pci_read32(d, (uint16_t)off);
                if (h == 0 || h == 0xFFFFFFFFu) break;
                ksnprintf(l, sizeof l, "\tCapabilities: [%03x v%u] Extended capability %04x", off,
                          (h >> 16) & 0xF, h & 0xFFFF);
                out(l, ctx);
                off = (int)(h >> 20) & 0xFFC;
            }
        }
    }
}

static void lspci_out(const char *line, void *ctx)
{
    (void)ctx;
    p_printf("%s\n", line);
}

static int lspci_main(int argc, char **argv)
{
    int flags = LSPCI_NAMES;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] != '-') { p_dprintf(2, "lspci: unexpected argument %s\n", a); return 2; }
        if (!strcmp(a, "-nn")) { flags |= LSPCI_NUMERIC | LSPCI_NAMES; continue; }
        for (int k = 1; a[k]; k++) {
            if (a[k] == 'n') flags = (flags | LSPCI_NUMERIC) & ~LSPCI_NAMES;
            else if (a[k] == 'v') flags |= LSPCI_VERBOSE;
            else { p_dprintf(2, "lspci: invalid option -- '%c'\n", a[k]); return 2; }
        }
    }
    pci_lspci(flags, lspci_out, 0);
    return 0;
}

const struct proc_prog pci_lspci_prog = {
    "lspci", lspci_main, "list PCI devices",
    "Usage: lspci [-n|-nn] [-v]\n"
    "List all PCI devices.\n"
    "  -n   show numeric class and vendor/device codes\n"
    "  -nn  show both names and numbers\n"
    "  -v   verbose: subsystem, IRQ, BARs and capabilities\n",
};
