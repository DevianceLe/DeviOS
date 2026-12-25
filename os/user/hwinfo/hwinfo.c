/* hwinfo.c -- the hardware report ("hw:" lines), a ring-3 program since the
 * kernel-minimal round (it was the kernel's hw_survey).
 *
 * Read-only: it lists what the machine has so we know what is worth a
 * driver.  The facts come from the kernel's read-only files (kernel/addons/power/hwfacts.c):
 *
 *   cpu      CPUID (unprivileged): brand, family/model/stepping, features
 *   smbios   /sys/firmware/dmi/tables/{smbios_entry_point,DMI}: make and
 *            model, BIOS, board, chassis, processor, each memory module and
 *            the battery (SMBIOS types 0,1,2,3,4,17,22)
 *   acpi     /sys/firmware/acpi/rsdp and tables/: every table with its OEM id
 *   vbe      /sys/firmware/vbe/info (real hardware)
 *   pci      /sys/bus/pci/devices/<bdf>/config: ids, class, IRQ line, BARs,
 *            and for AHCI/NVMe/xHCI/EHCI/HD-audio/the Radeon a few identifying
 *            registers read one at a time from resourceN (only when the BIOS
 *            left the device's memory decoding on)
 *
 *   hwinfo          the report on stdout
 *   hwinfo --log    each line into the kernel log (/dev/kmsg) instead, so
 *                   the log has it; dv-session runs this once per boot
 *                   (/usr/share/devios/boot-jobs.d/hwinfo) */
#include <stdint.h>
#include <stddef.h>
#include "klib.h"
#include "debug.h"
#include "vfs.h"
#include "dvsys.h"

static int to_kmsg = -1;
static char line[512];
static size_t ll;

static void emit(void)
{
    line[ll++] = '\n';
    if (to_kmsg >= 0) dv_write(to_kmsg, line, ll);  /* --log: the kernel log only (stdout is /dev/applog for a boot job) */
    else dv_write(1, line, ll);
    ll = 0;
}
static void p(const char *s)
{
    for (; *s; s++) {
        if (*s == '\n') { emit(); continue; }
        if (ll < sizeof line - 2) line[ll++] = *s;
    }
}
static void dec(uint32_t v) { char b[16]; ksnprintf(b, sizeof b, "%u", v); p(b); }
static void hx(uint32_t v, int digits)
{
    static const char H[] = "0123456789abcdef";
    char b[2] = { 0, 0 };
    for (int i = digits - 1; i >= 0; i--) { b[0] = H[(v >> (i * 4)) & 15]; p(b); }
}
static void hexn(uint64_t v) { char b[24]; ksnprintf(b, sizeof b, "0x%llx", (unsigned long long)v); p(b); }
static void str_n(const uint8_t *s, int max)
{
    char b[2] = { 0, 0 };
    for (int i = 0; i < max && s[i]; i++) { b[0] = (s[i] >= 32 && s[i] < 127) ? (char)s[i] : '?'; p(b); }
}
static uint16_t rd16(const uint8_t *a) { return (uint16_t)(a[0] | a[1] << 8); }
static uint32_t rd32(const uint8_t *a) { return (uint32_t)a[0] | (uint32_t)a[1] << 8 | (uint32_t)a[2] << 16 | (uint32_t)a[3] << 24; }
static uint64_t rd64(const uint8_t *a) { return rd32(a) | (uint64_t)rd32(a + 4) << 32; }
static int eq(const uint8_t *a, const char *b, int n)
{
    for (int i = 0; i < n; i++) if (a[i] != (uint8_t)b[i]) return 0;
    return 1;
}
/* a whole file (0 and *len 0 when it is not there) */
static uint8_t *slurp(const char *path, size_t *len, size_t max)
{
    void *d = 0;
    *len = 0;
    if (vfs_read_all(path, &d, len, max)) return 0;
    return d;
}

/* ------------------------------------------------------------------ CPU */
static void put32(char *d, uint32_t v)
{
    for (int i = 0; i < 4; i++) d[i] = (char)(v >> (8 * i));
}
static void cpuid(uint32_t leaf, uint32_t sub, uint32_t r[4])
{
    __asm__ volatile ("cpuid" : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3]) : "a"(leaf), "c"(sub));
}

static void survey_cpu(void)
{
    uint32_t r[4], top, ext;
    cpuid(0, 0, r);
    top = r[0];
    char vendor[13];
    put32(vendor, r[1]); put32(vendor + 4, r[3]); put32(vendor + 8, r[2]);
    vendor[12] = 0;
    cpuid(0x80000000u, 0, r);
    ext = r[0];
    p("hw: cpu ");
    if (ext >= 0x80000004u) {
        char b[49];
        for (uint32_t i = 0; i < 3; i++) {
            cpuid(0x80000002u + i, 0, r);
            for (int k = 0; k < 4; k++) put32(b + 16 * i + 4 * k, r[k]);
        }
        b[48] = 0;
        const char *s = b;
        while (*s == ' ') s++;
        p(s);
    } else p(vendor);
    cpuid(1, 0, r);
    uint32_t fam = (r[0] >> 8) & 15, model = (r[0] >> 4) & 15, step = r[0] & 15;
    if (fam == 15) fam += (r[0] >> 20) & 255;
    if (fam == 6 || fam >= 15) model |= ((r[0] >> 16) & 15) << 4;
    p(" ("); p(vendor); p(" family "); dec(fam); p(" model "); dec(model); p(" stepping "); dec(step); p(")\n");
    uint32_t c1 = r[2], d1 = r[3], b7 = 0, e1d = 0, e7d = 0;
    if (top >= 7) { cpuid(7, 0, r); b7 = r[1]; }
    if (ext >= 0x80000001u) { cpuid(0x80000001u, 0, r); e1d = r[3]; }
    if (ext >= 0x80000007u) { cpuid(0x80000007u, 0, r); e7d = r[3]; }
    p("hw: cpu features");
    static const struct { int reg, bit; const char *name; } F[] = {
        {0, 26, "sse2"}, {1, 0, "sse3"}, {1, 9, "ssse3"}, {1, 19, "sse4.1"}, {1, 20, "sse4.2"},
        {1, 23, "popcnt"}, {1, 25, "aes-ni"}, {1, 28, "avx"}, {1, 30, "rdrand"}, {1, 21, "x2apic"},
        {1, 31, "HYPERVISOR"}, {2, 5, "avx2"}, {2, 3, "bmi1"}, {2, 8, "bmi2"}, {2, 18, "rdseed"},
        {2, 29, "sha"}, {3, 20, "nx"}, {3, 26, "1g-pages"}, {4, 8, "invariant-tsc"},
    };
    for (unsigned i = 0; i < sizeof F / sizeof F[0]; i++) {
        uint32_t v = F[i].reg == 0 ? d1 : F[i].reg == 1 ? c1 : F[i].reg == 2 ? b7 : F[i].reg == 3 ? e1d : e7d;
        if (v >> F[i].bit & 1) { p(" "); p(F[i].name); }
    }
    p("\n");
}

/* ------------------------------------------------------------------ SMBIOS */
/* string number n (1-based) of the structure at s with formatted length len */
static const uint8_t *sm_str(const uint8_t *s, int n)
{
    if (n <= 0) return 0;
    const uint8_t *q = s + s[1];
    for (int i = 1; i < n; i++) {
        while (*q) q++;
        q++;
        if (!*q) return 0;
    }
    return *q ? q : 0;
}
static void sm_field(const char *label, const uint8_t *s, int off)
{
    if (off >= s[1]) return;
    const uint8_t *t = sm_str(s, s[off]);
    if (!t) return;
    p(label); str_n(t, 64);
}

static void survey_smbios(void)
{
    const uint8_t *ep = 0;
    uint64_t table = 0;
    uint32_t len = 0;
    size_t eplen = 0, tlen = 0;
    uint8_t *epb = slurp("/sys/firmware/dmi/tables/smbios_entry_point", &eplen, 64);
    uint8_t *tb = slurp("/sys/firmware/dmi/tables/DMI", &tlen, 0x100000);
    if (epb && eplen >= 24 && eq(epb, "_SM3_", 5)) { ep = epb; table = rd64(epb + 0x10); len = rd32(epb + 0x0C); }
    else if (epb && eplen >= 31 && eq(epb, "_SM_", 4) && eq(epb + 0x10, "_DMI_", 5)) { ep = epb; table = rd32(epb + 0x18); len = rd16(epb + 0x16); }
    if (len > tlen) len = (uint32_t)tlen;           /* the kernel's file is the table, as long as the entry point says */
    if (!ep || !table || !tb || !len) { p("hw: smbios none\n"); kmfree(epb); kmfree(tb); return; }
    p("hw: smbios "); dec(ep[0] == '_' && ep[3] == '3' ? ep[7] : ep[6]); p("."); dec(ep[0] == '_' && ep[3] == '3' ? ep[8] : ep[7]);
    p(" at "); hx((uint32_t)table, 8); p(", "); dec(len); p(" bytes\n");
    const uint8_t *s = tb, *end = s + len;
    int mem_n = 0;
    while (s + 4 <= end && s[1] >= 4) {
        uint8_t type = s[0];
        if (type == 127) break;
        switch (type) {
        case 0:
            p("hw: bios"); sm_field(" ", s, 4); sm_field(" ", s, 5); sm_field(", ", s, 8); p("\n"); break;
        case 1:
            p("hw: system"); sm_field(" ", s, 4); sm_field(" ", s, 5); sm_field(" ", s, 6);
            if (s[1] > 0x1A) { sm_field(", family ", s, 0x1A); }
            p("\n"); break;
        case 2:
            p("hw: board"); sm_field(" ", s, 4); sm_field(" ", s, 5); sm_field(" ", s, 6); p("\n"); break;
        case 3: {
            static const char *ch[] = { "?", "other", "unknown", "desktop", "low-profile desktop", "pizza box",
                "mini tower", "tower", "portable", "laptop", "notebook", "hand held", "docking station",
                "all in one", "sub notebook", "space-saving", "lunch box", "main server", "expansion",
                "sub", "bus expansion", "peripheral", "raid", "rack mount", "sealed-case", "multi-system",
                "compact pci", "advanced tca", "blade", "blade enclosure", "tablet", "convertible",
                "detachable", "iot gateway", "embedded pc", "mini pc", "stick pc" };
            uint8_t t = s[5] & 0x7F;
            p("hw: chassis "); p(t < sizeof ch / sizeof ch[0] ? ch[t] : "?"); p("\n"); break;
        }
        case 4:
            if (s[1] > 0x15) {
                p("hw: processor"); sm_field(" ", s, 0x10);
                p(", max "); dec(rd16(s + 0x14)); p(" MHz");
                if (s[1] > 0x25) { p(", "); dec(s[0x23]); p(" cores "); dec(s[0x25]); p(" threads"); }
                p("\n");
            }
            break;
        case 17:
            if (s[1] > 0x15) {
                uint32_t mb = rd16(s + 0x0C);
                if (mb == 0) break;                           /* empty slot */
                if (mb == 0x7FFF && s[1] > 0x1F) mb = rd32(s + 0x1C);
                else if (mb & 0x8000) mb = (mb & 0x7FFF) / 1024;   /* given in KB */
                static const char *mt[] = { [0x12] = "DDR", [0x13] = "DDR2", [0x18] = "DDR3",
                    [0x1A] = "DDR4", [0x1B] = "LPDDR", [0x1C] = "LPDDR2", [0x1D] = "LPDDR3",
                    [0x1E] = "LPDDR4", [0x22] = "DDR5", [0x23] = "LPDDR5" };
                uint8_t ty = s[0x12];
                p("hw: memory"); sm_field(" ", s, 0x10); p(" "); dec(mb); p(" MB ");
                p(ty < sizeof mt / sizeof mt[0] && mt[ty] ? mt[ty] : "type?");
                p(" "); dec(rd16(s + 0x15)); p(" MT/s");
                if (s[1] > 0x1A) { sm_field(", ", s, 0x17); sm_field(" ", s, 0x1A); }
                p("\n");
                mem_n++;
            }
            break;
        case 22:
            if (s[1] > 0x0D) {
                p("hw: battery"); sm_field(" ", s, 5); sm_field(" ", s, 8);
                p(", design "); dec(rd16(s + 0x0A)); p(" mWh"); p(" "); dec(rd16(s + 0x0C)); p(" mV\n");
            }
            break;
        }
        /* next structure: past the formatted area and the string set (ends 00 00) */
        const uint8_t *q = s + s[1];
        while (q + 1 < end && !(q[0] == 0 && q[1] == 0)) q++;
        s = q + 2;
    }
    if (!mem_n) p("hw: memory modules not listed\n");
    kmfree(epb);
    kmfree(tb);
}

/* ------------------------------------------------------------------ ACPI */
static void survey_acpi(void)
{
    size_t rl = 0;
    uint8_t *rsdp = slurp("/sys/firmware/acpi/rsdp", &rl, 64);
    if (!rsdp || rl < 20) { p("hw: acpi none\n"); kmfree(rsdp); return; }
    p("hw: acpi rev "); dec(rsdp[15]); p(" oem "); str_n(rsdp + 9, 6); p(", tables:");
    kmfree(rsdp);
    /* the tables the RSDT/XSDT lists (and the DSDT), by name */
    int e;
    vfs_file *d = vfs_open("/sys/firmware/acpi/tables", O_RDONLY | O_DIRECTORY, 0, &e);
    struct vfs_dirent de;
    while (d && vfs_readdir(d, &de) > 0) {
        if (de.name[0] == '.' || !strcmp(de.name, "XSDT") || !strcmp(de.name, "RSDT")) continue;
        char path[96];
        ksnprintf(path, sizeof path, "/sys/firmware/acpi/tables/%s", de.name);
        uint8_t h[36];
        vfs_file *f = vfs_open(path, O_RDONLY, 0, &e);
        if (!f) continue;
        ssize_t n = vfs_read(f, h, sizeof h);
        vfs_close(f);
        if (n < 16) continue;
        p(" "); str_n(h, 4); p("("); str_n(h + 10, 6); p(")");
    }
    if (d) vfs_close(d);
    p("\n");
}

/* ------------------------------------------------------------------ VBE */
static void survey_vbe(void)
{
    size_t n = 0;
    uint8_t *v = slurp("/sys/firmware/vbe/info", &n, 4096);
    if (!v || n < 512 + 4 * 48 || !eq(v, "VESA", 4)) { kmfree(v); return; }   /* only a real-hardware boot has it */
    uint16_t ver = rd16(v + 4);
    p("hw: vbe "); dec(ver >> 8); p("."); dec(ver & 0xFF);
    p(", "); dec((uint32_t)rd16(v + 18) * 64 / 1024); p(" MB video memory");
    static const char *const lab[4] = { ", oem ", ", ", " ", " rev " };
    for (int k = 0; k < 4; k++) {
        const uint8_t *t = v + 512 + 48 * k;
        if (!t[0] || (k && ver < 0x200)) continue;
        p(lab[k]); str_n(t, 48);
    }
    p("\n");
    kmfree(v);
}

/* ------------------------------------------------------------------ PCI */
static uint8_t conf[256];          /* the function's config space (from .../config) */
static char fdir[64];              /* /sys/bus/pci/devices/0000:BB:DD.F */
static uint32_t cfg(int off) { return rd32(conf + (off & 0xFC)); }

static const char *class_name(uint32_t cls, uint32_t sub, uint32_t pif)
{
    switch (cls) {
    case 0x01:
        return sub == 0x01 ? "IDE controller" : sub == 0x06 ? (pif == 1 ? "SATA controller (AHCI)" : "SATA controller")
             : sub == 0x08 ? "NVMe SSD controller" : sub == 0x04 ? "RAID controller" : "storage controller";
    case 0x02: return sub == 0x00 ? "Ethernet" : "network controller (likely Wi-Fi)";
    case 0x03: return sub == 0x00 ? "VGA graphics" : "display controller";
    case 0x04: return sub == 0x03 ? "HD audio" : sub == 0x01 ? "audio" : "multimedia";
    case 0x05: return "memory controller";
    case 0x06:
        return sub == 0x00 ? "host bridge" : sub == 0x01 ? "ISA/LPC bridge" : sub == 0x04 ? "PCI bridge"
             : sub == 0x80 ? "bridge" : "bridge";
    case 0x07: return "communication controller";
    case 0x08: return sub == 0x05 ? "SD host controller" : "system peripheral";
    case 0x09: return "input device";
    case 0x0C:
        if (sub == 0x03) return pif == 0x30 ? "USB 3 (xHCI)" : pif == 0x20 ? "USB 2 (EHCI)"
                              : pif == 0x10 ? "USB 1 (OHCI)" : pif == 0x00 ? "USB 1 (UHCI)" : "USB";
        return sub == 0x05 ? "SMBus" : sub == 0x00 ? "FireWire" : "serial bus";
    case 0x0D: return sub == 0x11 ? "Bluetooth" : "wireless controller";
    case 0x10: return "encryption controller";
    case 0x11: return "signal processing";
    case 0x12: return "processing accelerator";
    case 0x13: return "instrumentation";
    }
    return "other";
}

/* a 32-bit register of memory BAR `bar` (kernel/addons/power/hwfacts.c's resourceN: one
 * aligned 4-byte read at a time, only while memory decoding is on) */
static int mmio_ok(const uint64_t *bars, int bar) { return bars[bar] && (cfg(4) & 2); }
static uint32_t mm32(int bar, uint32_t off)
{
    char path[96];
    uint32_t v = 0xFFFFFFFFu;
    int e;
    ksnprintf(path, sizeof path, "%s/resource%d", fdir, bar);
    vfs_file *f = vfs_open(path, O_RDONLY, 0, &e);
    if (f) { if (vfs_pread(f, &v, 4, off) != 4) v = 0xFFFFFFFFu; vfs_close(f); }
    return v;
}

static void device_detail(uint32_t cls, uint32_t sub, uint32_t pif, const uint64_t *bars)
{
    if (cls == 0x01 && sub == 0x06 && pif == 1 && mmio_ok(bars, 5)) {
        uint32_t cap = mm32(5, 0), pi = mm32(5, 0x0C), vs = mm32(5, 0x10);
        p("hw:   ahci "); dec(vs >> 16); p("."); dec((vs >> 8) & 0xFF);
        p(", "); dec((cap & 31) + 1); p(" ports, implemented "); hx(pi, 8);
        p(cap >> 31 & 1 ? ", 64-bit DMA" : "");
        for (int i = 0; i < 32; i++) {
            if (!(pi >> i & 1)) continue;
            uint32_t ssts = mm32(5, 0x100 + 0x80 * i + 0x28), sig = mm32(5, 0x100 + 0x80 * i + 0x24);
            if ((ssts & 15) != 3) continue;               /* no device present */
            p("; port "); dec(i); p(sig == 0x00000101 ? " SATA disk" : sig == 0xEB140101 ? " ATAPI (optical)"
                                   : sig == 0x96690101 ? " port multiplier" : " device");
            p(" gen "); dec((ssts >> 4) & 15);
        }
        p("\n");
    } else if (cls == 0x01 && sub == 0x08 && mmio_ok(bars, 0)) {
        uint32_t vs = mm32(0, 8), caplo = mm32(0, 0);
        p("hw:   nvme "); dec(vs >> 16); p("."); dec((vs >> 8) & 0xFF);
        p(", max queue entries "); dec((caplo & 0xFFFF) + 1); p("\n");
    } else if (cls == 0x0C && sub == 0x03 && pif == 0x30 && mmio_ok(bars, 0)) {
        uint32_t c = mm32(0, 0), hcs1 = mm32(0, 4);
        p("hw:   xhci "); hx(c >> 16, 4); p(", "); dec(hcs1 >> 24); p(" ports, "); dec(hcs1 & 0xFF); p(" device slots\n");
    } else if (cls == 0x0C && sub == 0x03 && pif == 0x20 && mmio_ok(bars, 0)) {
        uint32_t hcs = mm32(0, 4);
        p("hw:   ehci "); dec(hcs & 15); p(" ports\n");
    } else if (cls == 0x04 && sub == 0x03 && mmio_ok(bars, 0)) {
        uint32_t r0 = mm32(0, 0), g = r0 & 0xFFFF, st = mm32(0, 0x0C) >> 16;
        uint32_t vmin = r0 >> 16 & 0xFF, vmaj = r0 >> 24;
        p("hw:   hda "); dec(vmaj); p("."); dec(vmin); p(", "); dec(g >> 12); p(" out "); dec(g >> 8 & 15);
        p(" in streams, codecs seen "); hx(st & 0x7FFF, 4); p("\n");
    } else if (cls == 0x03 && cfg(0) == 0x15dd1002u && mmio_ok(bars, 5)) {
        /* the Radeon (Raven Ridge) APU: its VRAM carve-out (RCC_CONFIG_MEMSIZE) */
        p("hw:   gpu AMD Raven Ridge (Vega, gfx9, DCN 1.0), "); dec(mm32(5, 0xde3 * 4));
        p(" MB VRAM carve-out; driver: the amdgpu module (gpuinfo)\n");
    }
}

static void one_function(const char *name)
{
    /* name: 0000:BB:DD.F */
    unsigned b = (unsigned)kstrtoul(name + 5, 0, 16), d = (unsigned)kstrtoul(name + 8, 0, 16), f = (unsigned)kstrtoul(name + 11, 0, 16);
    char path[96];
    ksnprintf(fdir, sizeof fdir, "/sys/bus/pci/devices/%s", name);
    ksnprintf(path, sizeof path, "%s/config", fdir);
    int e;
    vfs_file *cf = vfs_open(path, O_RDONLY, 0, &e);
    if (!cf) return;
    memset(conf, 0xFF, sizeof conf);
    ssize_t got = vfs_pread(cf, conf, sizeof conf, 0);
    vfs_close(cf);
    if (got < 64) return;
    uint32_t id = cfg(0);
    uint32_t cr = cfg(8), hdr = cfg(0x0C) >> 16 & 0x7F;
    uint32_t cls = cr >> 24, sub = cr >> 16 & 0xFF, pif = cr >> 8 & 0xFF, rev = cr & 0xFF;
    uint64_t bars[6] = { 0 };
    p("hw: pci "); hx(b, 2); p(":"); hx(d, 2); p("."); dec(f);
    p(" "); hx(id & 0xFFFF, 4); p(":"); hx(id >> 16, 4); p(" rev "); hx(rev, 2);
    p(" ["); hx(cls, 2); hx(sub, 2); hx(pif, 2); p("] "); p(class_name(cls, sub, pif));
    if (hdr == 0) {
        uint32_t ss = cfg(0x2C), irq = cfg(0x3C) & 0xFF;
        if (ss && ss != 0xFFFFFFFFu) { p(", subsystem "); hx(ss & 0xFFFF, 4); p(":"); hx(ss >> 16, 4); }
        if (irq && irq != 0xFF) { p(", irq "); dec(irq); }
        for (int i = 0; i < 6; i++) {
            uint32_t v = cfg(0x10 + 4 * i);
            if (!v) continue;
            if (v & 1) { bars[i] = v & ~3u; p(", io "); hx(v & ~3u, 4); continue; }
            uint64_t a = v & ~15u;
            if ((v >> 1 & 3) == 2 && i < 5) { a |= (uint64_t)cfg(0x14 + 4 * i) << 32; bars[i] = a; i++; }
            else bars[i] = a;
            if (a) { p(", mem "); hexn(a); }
        }
    } else if (hdr == 1) {
        uint32_t bus = cfg(0x18);
        p(", buses "); dec(bus >> 8 & 0xFF); p("-"); dec(bus >> 16 & 0xFF);
    }
    p("\n");
    if (hdr == 0) device_detail(cls, sub, pif, bars);
}

static void survey_pci(void)
{
    int n = 0, e;
    vfs_file *d = vfs_open("/sys/bus/pci/devices", O_RDONLY | O_DIRECTORY, 0, &e);
    struct vfs_dirent de;
    while (d && vfs_readdir(d, &de) > 0) {      /* sorted by name: bus, device, function */
        if (strlen(de.name) != 12 || strncmp(de.name, "0000:", 5)) continue;
        one_function(de.name);
        n++;
    }
    if (d) vfs_close(d);
    p("hw: pci "); dec((uint32_t)n); p(" functions\n");
}

int main(int argc, char **argv)
{
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--log")) to_kmsg = dv_open("/dev/kmsg", DV_O_WRONLY, 0);
        else { p("usage: hwinfo [--log]\n"); return 2; }
    }
    p("hw: --- hardware survey (read only) ---\n");
    survey_cpu();
    survey_smbios();
    survey_acpi();
    survey_vbe();
    survey_pci();
    p("hw: --- end of survey ---\n");
    return 0;
}
