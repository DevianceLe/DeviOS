/* hwfacts.c -- the firmware's and the PCI bus's facts as
 * read-only files, for the ring-3 hardware report (/usr/bin/hwinfo,
 * user/hwinfo/; it was the kernel's hw_survey in hwinfo.c).  Names as on
 * Linux where Linux has the file:
 *
 *   /sys/firmware/dmi/tables/smbios_entry_point   the SMBIOS entry point
 *   /sys/firmware/dmi/tables/DMI                  the SMBIOS structure table
 *   /sys/firmware/acpi/tables/<SIG>[N]            each table the RSDT/XSDT
 *                                                 lists (N from 1 when a
 *                                                 signature repeats: SSDT1..),
 *                                                 and the RSDT/XSDT itself
 *   /sys/firmware/acpi/rsdp                       (DeviOS) the RSDP, 36 bytes
 *   /sys/firmware/vbe/info                        (DeviOS) the VBE controller
 *                                                 info stage 2 left at 0xB000
 *                                                 (real hardware only), then
 *                                                 its four far strings (oem,
 *                                                 vendor, product, revision),
 *                                                 48 bytes each
 *   /sys/bus/pci/devices/0000:BB:DD.F/config      256 bytes of config space
 *   /sys/bus/pci/devices/0000:BB:DD.F/{vendor,device,class,revision,
 *       subsystem_vendor,subsystem_device,irq,resource}   the same text as on
 *                                                 Linux (unix-tools: what
 *                                                 Alpine's lspci reads next to
 *                                                 config; without them it
 *                                                 says "Illegal Vendor ID")
 *   /sys/bus/pci/devices/0000:BB:DD.F/resourceN   a memory BAR's registers:
 *                                                 only single aligned 4-byte
 *                                                 reads (one register per
 *                                                 read: a `cat` gets EINVAL,
 *                                                 so no read-to-clear register
 *                                                 is touched by accident), and
 *                                                 only while the device's
 *                                                 memory decoding is on
 *
 * Every file is read when it is read: nothing is copied at boot (ACPI and
 * SMBIOS memory is not E820-usable, so mem.c never hands it out).  Mode
 * 0400: root's (every DeviOS program runs as root; the point is no writes).
 * The kernel itself needs none of these facts: its drivers find their
 * devices through pci.c, power.c and smp.c read ACPI themselves.
 *
 * THE MODULE hwfacts (hwfacts.ko, package mod-hwfacts), loaded at
 * every start (module.c autoload).  The files go with it; without it hwinfo
 * and Settings > Devices have nothing to read, and nothing else changes. */
#include <stdint.h>
#include <stddef.h>
#include "klib.h"
#include "debug.h"
#include "vfs.h"
#include "pci.h"
#include "module.h"

static struct module *hw_self;
#define hw_node(path, ops, ctx) vfs_synth_node_mod(path, S_IFREG | 0400, 0, ops, ctx, hw_self)

#define LOW(a) ((const volatile uint8_t *)(uintptr_t)(a))

static uint16_t rd16(const volatile uint8_t *a) { return (uint16_t)(a[0] | a[1] << 8); }
static uint32_t rd32(const volatile uint8_t *a) { return (uint32_t)a[0] | (uint32_t)a[1] << 8 | (uint32_t)a[2] << 16 | (uint32_t)a[3] << 24; }
static uint64_t rd64(const volatile uint8_t *a) { return rd32(a) | (uint64_t)rd32(a + 4) << 32; }
static int eq(const volatile uint8_t *a, const char *b, int n)
{
    for (int i = 0; i < n; i++) if (a[i] != (uint8_t)b[i]) return 0;
    return 1;
}

/* ------------------------------------------------------------ physical ranges */
struct span { uint64_t pa; uint32_t len; };
#define SPANS 80
static struct span spans[SPANS];
static int nspans;

static ssize_t span_read(void *ctx, void *buf, size_t n, uint64_t off, int fl)
{
    (void)fl;
    const struct span *s = ctx;
    if (off >= s->len) return 0;
    if (n > s->len - off) n = (size_t)(s->len - off);
    const volatile uint8_t *p = LOW(s->pa + off);
    for (size_t i = 0; i < n; i++) ((uint8_t *)buf)[i] = p[i];
    return (ssize_t)n;
}
static uint64_t span_size(void *ctx) { return ((const struct span *)ctx)->len; }
static const struct vfs_node_ops span_ops = { 0, span_read, 0, 0, 0, 0, span_size };

static void span_node(const char *path, uint64_t pa, uint32_t len)
{
    if (nspans >= SPANS || !pa || pa + len > 0x100000000ull || !len) return;
    struct span *s = &spans[nspans++];
    s->pa = pa;
    s->len = len;
    hw_node(path, &span_ops, s);
}

/* ------------------------------------------------------------ SMBIOS */
static void smbios(void)
{
    for (uint32_t a = 0xF0000; a < 0x100000; a += 16) {
        const volatile uint8_t *q = LOW(a);
        if (eq(q, "_SM3_", 5)) {
            span_node("/sys/firmware/dmi/tables/smbios_entry_point", a, q[6] >= 24 && q[6] <= 32 ? q[6] : 24);
            span_node("/sys/firmware/dmi/tables/DMI", rd64(q + 0x10), rd32(q + 0x0C) <= 0x100000 ? rd32(q + 0x0C) : 0);
            return;
        }
        if (eq(q, "_SM_", 4) && eq(q + 0x10, "_DMI_", 5)) {
            span_node("/sys/firmware/dmi/tables/smbios_entry_point", a, q[5] >= 31 && q[5] <= 32 ? q[5] : 31);
            span_node("/sys/firmware/dmi/tables/DMI", rd32(q + 0x18), rd16(q + 0x16));
            return;
        }
    }
}

/* ------------------------------------------------------------ ACPI */
static const volatile uint8_t *rsdp_scan(uint32_t from, uint32_t to)
{
    for (uint32_t a = from; a + 20 <= to; a += 16) {
        const volatile uint8_t *q = LOW(a);
        if (eq(q, "RSD PTR ", 8)) {
            uint8_t sum = 0;
            for (int i = 0; i < 20; i++) sum += q[i];
            if (!sum) return q;
        }
    }
    return 0;
}

static void acpi(void)
{
    uint32_t ebda = (uint32_t)(*(volatile uint16_t *)0x40E) << 4;
    const volatile uint8_t *rsdp = 0;
    if (ebda >= 0x80000 && ebda < 0xA0000) rsdp = rsdp_scan(ebda, ebda + 1024);
    if (!rsdp) rsdp = rsdp_scan(0xE0000, 0x100000);
    if (!rsdp) return;
    span_node("/sys/firmware/acpi/rsdp", (uintptr_t)rsdp, rsdp[15] >= 2 ? 36 : 20);
    uint64_t x = rsdp[15] >= 2 ? rd64(rsdp + 24) : 0, root;
    int wide = x && x < 0x100000000ull && eq(LOW(x), "XSDT", 4);
    root = wide ? x : rd32(rsdp + 16);
    if (!root || root >= 0x100000000ull) return;
    const volatile uint8_t *rt = LOW(root);
    uint32_t rlen = rd32(rt + 4);
    if (rlen < 36 || rlen > 65536) return;
    span_node(wide ? "/sys/firmware/acpi/tables/XSDT" : "/sys/firmware/acpi/tables/RSDT", root, rlen);
    uint32_t n = (rlen - 36) / (wide ? 8 : 4);
    if (n > 64) n = 64;
    uint64_t ta[64];
    for (uint32_t i = 0; i < n; i++) ta[i] = wide ? rd64(rt + 36 + 8 * i) : rd32(rt + 36 + 4 * i);
    for (uint32_t i = 0; i < n; i++) {
        if (!ta[i] || ta[i] >= 0x100000000ull) continue;
        const volatile uint8_t *t = LOW(ta[i]);
        char sig[5] = { (char)t[0], (char)t[1], (char)t[2], (char)t[3], 0 };
        int same = 0, nth = 0;
        for (uint32_t k = 0; k < n; k++) {
            if (!ta[k] || ta[k] >= 0x100000000ull || !eq(LOW(ta[k]), sig, 4)) continue;
            same++;
            if (k <= i) nth++;
        }
        for (int k = 0; k < 4; k++) if (sig[k] < '!' || sig[k] > '~' || sig[k] == '/') sig[k] = '_';
        char path[64];
        if (same > 1) ksnprintf(path, sizeof path, "/sys/firmware/acpi/tables/%s%d", sig, nth);
        else ksnprintf(path, sizeof path, "/sys/firmware/acpi/tables/%s", sig);
        uint32_t len = rd32(t + 4);
        span_node(path, ta[i], len >= 36 && len <= (4u << 20) ? len : 36);
        /* the FADT's DSDT (and FACS) are not in the RSDT/XSDT: Linux lists the DSDT too */
        if (eq(t, "FACP", 4) && len >= 44) {
            uint64_t d = len >= 148 ? rd64(t + 140) : 0;
            if (!d) d = rd32(t + 40);
            if (d && d < 0x100000000ull && eq(LOW(d), "DSDT", 4))
                span_node("/sys/firmware/acpi/tables/DSDT", d, rd32(LOW(d) + 4) <= (4u << 20) ? rd32(LOW(d) + 4) : 36);
        }
    }
}

/* ------------------------------------------------------------ VBE */
static uint8_t vbe[512 + 4 * 48];

static ssize_t vbe_read(void *ctx, void *buf, size_t n, uint64_t off, int fl)
{
    (void)ctx; (void)fl;
    if (off >= sizeof vbe) return 0;
    if (n > sizeof vbe - off) n = (size_t)(sizeof vbe - off);
    memcpy(buf, vbe + off, n);
    return (ssize_t)n;
}
static uint64_t vbe_size(void *ctx) { (void)ctx; return sizeof vbe; }
static const struct vfs_node_ops vbe_ops = { 0, vbe_read, 0, 0, 0, 0, vbe_size };

static void vbe_info(void)
{
    const volatile uint8_t *v = LOW(0xB000);
    if (!eq(v, "VESA", 4)) return;                 /* only a real-hardware boot leaves it */
    for (int i = 0; i < 512; i++) vbe[i] = v[i];
    static const int at[4] = { 6, 22, 26, 30 };    /* OemString, Vendor, ProductName, ProductRev */
    for (int k = 0; k < 4; k++) {
        uint32_t fp = rd32(v + at[k]), a = ((fp >> 16) << 4) + (fp & 0xFFFF);
        if (!fp || a >= 0x100000 || (k && rd16(v + 4) < 0x200)) continue;
        for (int i = 0; i < 47 && LOW(a)[i]; i++) vbe[512 + 48 * k + i] = LOW(a)[i];
    }
    hw_node("/sys/firmware/vbe/info", &vbe_ops, 0);
}

/* ------------------------------------------------------------ PCI */
#define PCI_CTX(i, bar) ((void *)(uintptr_t)((uint32_t)(i) << 3 | (uint32_t)(bar)))   /* bar 7: config */

static ssize_t pci_node_read(void *ctx, void *buf, size_t n, uint64_t off, int fl)
{
    (void)fl;
    uint32_t c = (uint32_t)(uintptr_t)ctx;
    const struct pci_dev *d = pci_get((int)(c >> 3));
    int bar = (int)(c & 7);
    if (!d) return -ENODEV;
    if (bar == 7) {
        if (off >= 256) return 0;
        if (n > 256 - off) n = (size_t)(256 - off);
        for (size_t i = 0; i < n; i++) ((uint8_t *)buf)[i] = pci_read8(d, (uint16_t)(off + i));
        return (ssize_t)n;
    }
    if (n != 4 || (off & 3)) return -EINVAL;
    if (off + 4 > d->bar_size[bar]) return 0;
    if (!(pci_read16(d, 4) & 2)) return -EIO;      /* memory decoding off: the registers are not there */
    volatile uint8_t *m = pci_map_bar(d, bar);
    if (!m) return -EIO;
    uint32_t v = *(volatile uint32_t *)(m + off);
    memcpy(buf, &v, 4);
    return 4;
}
static uint64_t pci_node_size(void *ctx)
{
    uint32_t c = (uint32_t)(uintptr_t)ctx;
    const struct pci_dev *d = pci_get((int)(c >> 3));
    return !d ? 0 : (c & 7) == 7 ? 256 : d->bar_size[c & 7];
}
static const struct vfs_node_ops pci_node_ops = { 0, pci_node_read, 0, 0, 0, 0, pci_node_size };

/* unix-tools: the small text files of a function, as Linux writes them (pciutils' sysfs method needs vendor, device, class,
 * irq and resource; it reads the rest from config when they are missing).  resource: the six BARs and the ROM, "start end
 * flags" with Linux's IORESOURCE_IO 0x100 / _MEM 0x200 / _PREFETCH 0x2000 / _MEM_64 0x100000 and the BAR's own low bits */
enum { PT_VENDOR, PT_DEVICE, PT_CLASS, PT_REVISION, PT_SVENDOR, PT_SDEVICE, PT_IRQ, PT_RESOURCE, PT_N };
static const char *const pci_text_name[PT_N] = { "vendor", "device", "class", "revision", "subsystem_vendor", "subsystem_device",
                                                 "irq", "resource" };
#define PCI_TCTX(i, k) ((void *)(uintptr_t)((uint32_t)(i) << 4 | (uint32_t)(k)))

static size_t pci_text(void *ctx, char *b, size_t cap)
{
    uint32_t c = (uint32_t)(uintptr_t)ctx;
    const struct pci_dev *d = pci_get((int)(c >> 4));
    int n = 0;
    if (!d) return 0;
    switch (c & 15) {
    case PT_VENDOR: n = ksnprintf(b, cap, "0x%04x\n", d->vendor); break;
    case PT_DEVICE: n = ksnprintf(b, cap, "0x%04x\n", d->device); break;
    case PT_CLASS: n = ksnprintf(b, cap, "0x%02x%02x%02x\n", d->class_code, d->subclass, d->prog_if); break;
    case PT_REVISION: n = ksnprintf(b, cap, "0x%02x\n", d->revision); break;
    case PT_SVENDOR: n = ksnprintf(b, cap, "0x%04x\n", d->subsys_vendor); break;
    case PT_SDEVICE: n = ksnprintf(b, cap, "0x%04x\n", d->subsys_id); break;
    case PT_IRQ: n = ksnprintf(b, cap, "%u\n", d->irq_line == 0xFF ? 0u : d->irq_line); break;
    case PT_RESOURCE:
        for (int k = 0; k < 7; k++) {
            uint64_t start = 0, end = 0, fl = 0;
            int hdr = d->header_type & 0x7F, bars = hdr == 0 ? 6 : hdr == 1 ? 2 : 0;
            if (k < bars && d->bar_size[k] && !(k && d->bar_64[k - 1])) {
                uint32_t raw = pci_read32(d, (uint16_t)(0x10 + 4 * k));
                start = d->bar[k];
                end = start + d->bar_size[k] - 1;
                fl = d->bar_io[k] ? 0x100 | (raw & 3) : 0x200 | (raw & 0xF) | (raw & 8 ? 0x2000 : 0) | (d->bar_64[k] ? 0x100000 : 0);
            }
            n += ksnprintf(b + n, cap - (size_t)n, "0x%016llx 0x%016llx 0x%016llx\n", (unsigned long long)start,
                           (unsigned long long)end, (unsigned long long)fl);
            if ((size_t)n >= cap) break;
        }
        break;
    }
    return n < 0 ? 0 : (size_t)n < cap ? (size_t)n : cap - 1;
}
static ssize_t pci_text_read(void *ctx, void *buf, size_t n, uint64_t off, int fl)
{
    (void)fl;
    char t[512];
    size_t l = pci_text(ctx, t, sizeof t);
    if (off >= l) return 0;
    if (n > l - off) n = (size_t)(l - off);
    memcpy(buf, t + off, n);
    return (ssize_t)n;
}
static uint64_t pci_text_size(void *ctx)
{
    char t[512];
    return pci_text(ctx, t, sizeof t);
}
static const struct vfs_node_ops pci_text_ops = { .read = pci_text_read, .size = pci_text_size };

static void pci_nodes(void)
{
    for (int i = 0; i < pci_count(); i++) {
        const struct pci_dev *d = pci_get(i);
        char path[80];
        ksnprintf(path, sizeof path, "/sys/bus/pci/devices/0000:%02x:%02x.%x/config", d->bus, d->dev, d->fn);
        hw_node(path, &pci_node_ops, PCI_CTX(i, 7));
        for (int k = 0; k < PT_N; k++) {
            ksnprintf(path, sizeof path, "/sys/bus/pci/devices/0000:%02x:%02x.%x/%s", d->bus, d->dev, d->fn, pci_text_name[k]);
            hw_node(path, &pci_text_ops, PCI_TCTX(i, k));
        }
        for (int b = 0; b < 6; b++) {
            if (d->bar_io[b] || !d->bar[b] || !d->bar_size[b]) continue;
            ksnprintf(path, sizeof path, "/sys/bus/pci/devices/0000:%02x:%02x.%x/resource%d", d->bus, d->dev, d->fn, b);
            hw_node(path, &pci_node_ops, PCI_CTX(i, b));
        }
    }
}

static int hw_init(struct module *self)
{
    hw_self = self;
    smbios();
    acpi();
    vbe_info();
    pci_nodes();
    klog(KLOG_INFO, "hw: the hardware report is /usr/bin/hwinfo (pci functions %d, firmware tables %d)", pci_count(), nspans);
    return 0;
}

MOD_INFO_BEGIN("hwfacts", "1.0", "Hardware facts for hwinfo: firmware tables, PCI config space")
    .init = hw_init,
MOD_INFO_END
