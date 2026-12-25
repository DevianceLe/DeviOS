/* lspci.c -- lspci (/proc/pci: kernel/pci.c). */
#include "sys.h"

#define PCI "/proc/pci"
enum { WHERE, IDS, CLASS, SUBCLASS, INTERFACE, REVISION, HEADER, IRQ, PIN, SUBSYSTEM, BARS, FIELDS };   /* a function's line */

/* ----------------------------------------------------------------- names */
static const struct { uint16_t cs; const char *name; } cnames[] = {
    { 0x0000, "Non-VGA unclassified device" }, { 0x0001, "VGA compatible unclassified device" },
    { 0x0100, "SCSI storage controller" }, { 0x0101, "IDE interface" }, { 0x0104, "RAID bus controller" },
    { 0x0105, "ATA controller" }, { 0x0106, "SATA controller" }, { 0x0107, "Serial Attached SCSI controller" },
    { 0x0108, "Non-Volatile memory controller" }, { 0x0180, "Mass storage controller" },
    { 0x0200, "Ethernet controller" }, { 0x0280, "Network controller" }, { 0x0300, "VGA compatible controller" },
    { 0x0302, "3D controller" }, { 0x0380, "Display controller" }, { 0x0401, "Multimedia audio controller" },
    { 0x0403, "Audio device" }, { 0x0480, "Multimedia controller" }, { 0x0500, "RAM memory" },
    { 0x0580, "Memory controller" }, { 0x0600, "Host bridge" }, { 0x0601, "ISA bridge" }, { 0x0604, "PCI bridge" },
    { 0x0680, "Bridge" }, { 0x0700, "Serial controller" }, { 0x0780, "Communication controller" },
    { 0x0805, "SD Host controller" }, { 0x0806, "IOMMU" }, { 0x0880, "System peripheral" },
    { 0x0c00, "FireWire (IEEE 1394)" }, { 0x0c03, "USB controller" }, { 0x0c05, "SMBus" },
    { 0x0c80, "Serial bus controller" }, { 0x0d11, "Bluetooth" }, { 0x1080, "Encryption controller" },
    { 0x1101, "Signal processing controller" }, { 0x1180, "Signal processing controller" },
    { 0x1300, "Non-Essential Instrumentation" },
};
static const char *const classes[] = {
    "Unclassified device", "Mass storage controller", "Network controller", "Display controller",
    "Multimedia controller", "Memory controller", "Bridge", "Communication controller",
    "Generic system peripheral", "Input device controller", "Docking station", "Processor",
    "Serial bus controller", "Wireless controller", "Intelligent controller",
    "Satellite communications controller", "Encryption controller", "Signal processing controller",
};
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

static const char *class_name(unsigned c, unsigned s)
{
    for (size_t i = 0; i < KARRAY_SIZE(cnames); i++)
        if (cnames[i].cs == (c << 8 | s)) return cnames[i].name;
    return c < KARRAY_SIZE(classes) ? classes[c] : "Unassigned class";
}
static const char *vendor_name(unsigned v)
{
    for (size_t i = 0; i < KARRAY_SIZE(vnames); i++) if (vnames[i].v == v) return vnames[i].name;
    return 0;
}
static const char *device_name(unsigned v, unsigned d)
{
    for (size_t i = 0; i < KARRAY_SIZE(dnames); i++) if (dnames[i].v == v && dnames[i].d == d) return dnames[i].name;
    return 0;
}
static const char *cap_name(unsigned id)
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

/* ----------------------------------------------------------------- the listing */
static int shown;                       /* the function being shown: its line's number */

/* a dword of its configuration space; all ones beyond 0x100 on a machine without the memory window for that */
static uint32_t cfg(unsigned off)
{
    char cmd[32], *t = 0;
    ksnprintf(cmd, sizeof cmd, "%x %x", shown, off & ~3u);
    uint32_t v = sys_command(PCI, cmd, &t) == 0 && t ? (uint32_t)kstrtoul(t, 0, 16) : 0;
    kmfree(t);
    return v;
}

static void show_size(uint64_t s)
{
    int u = 0;
    while (u < 3 && s >= 1024 && !(s & 1023)) { s >>= 10; u++; }
    p_printf(" [size=%llu%.1s]\n", (unsigned long long)s, &"\0KMG"[u]);
}

static void verbose(char **f)
{
    uint32_t h = cfg(0x04), command = h & 0xFFFF, status = h >> 16;
    if (strncmp(f[SUBSYSTEM], "0000:", 5)) p_printf("\tSubsystem: %s\n", f[SUBSYSTEM]);
    p_printf("\tFlags: %s", command & 4 ? "bus master" : "no bus master");
    if (strcmp(f[PIN], "0")) p_printf(", IRQ %s", f[IRQ]);
    p_printf("\n");
    for (char *p = f[BARS]; *p; ) {
        char *e;
        unsigned b = (unsigned)kstrtoul(p, &e, 10);
        unsigned long long at = kstrtoull(e + 1, &e, 16), size = kstrtoull(e + 1, &e, 16);
        int io = 0, wide = 0;
        for (p = *e ? e + 1 : e; *p && *p != ' '; p++) { io |= *p == 'i'; wide |= *p == 'w'; }
        while (*p == ' ') p++;
        if (b > 5) break;
        if (io) p_printf("\tRegion %u: I/O ports at %04llx", b, at);
        else p_printf("\tRegion %u: Memory at %08llx (%s-bit, %sprefetchable)", b, at, wide ? "64" : "32", cfg(0x10 + 4 * b) & 8 ? "" : "non-");
        show_size(size);
    }
    if ((kstrtoul(f[HEADER], 0, 16) & 0x7F) == 1) {
        h = cfg(0x18);
        p_printf("\tBus: primary=%02x, secondary=%02x, subordinate=%02x\n", h & 0xFF, (h >> 8) & 0xFF, (h >> 16) & 0xFF);
    }
    unsigned off = status & 0x10 ? cfg(0x34) & 0xFC : 0;
    for (int k = 0; off >= 0x40 && k < 48; k++, off = (h >> 8) & 0xFC) {
        h = cfg(off);
        p_printf("\tCapabilities: [%02x] %s (%02x)\n", off, cap_name(h & 0xFF), h & 0xFF);
    }
    off = 0x100;
    for (int k = 0; off >= 0x100 && k < 96; k++, off = (h >> 20) & 0xFFC) {
        h = cfg(off);
        if (h == 0 || h == 0xFFFFFFFFu) break;
        p_printf("\tCapabilities: [%03x v%u] Extended capability %04x\n", off, (h >> 16) & 0xF, h & 0xFFFF);
    }
}

int lspci_main(int argc, char **argv)
{
    int numbers = 0, names = 1, more = 0, e;
    char *f[FIELDS], *l;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] != '-') { p_dprintf(2, "lspci: unexpected argument %s\n", a); return 2; }
        if (!strcmp(a, "-nn")) { numbers = names = 1; continue; }
        for (int k = 1; a[k]; k++) {
            if (a[k] == 'n') { numbers = 1; names = 0; }
            else if (a[k] == 'v') more = 1;
            else { p_dprintf(2, "lspci: invalid option -- '%c'\n", a[k]); return 2; }
        }
    }
    char *t = sys_text(PCI, &e);
    if (!t) return sys_missing(argc, argv, PCI, e);
    for (char *p = t; (l = sys_line(&p)); shown++) {
        if (sys_split(l, ' ', f, FIELDS) < BARS) continue;
        unsigned c = (unsigned)kstrtoul(f[CLASS], 0, 16), s = (unsigned)kstrtoul(f[SUBCLASS], 0, 16);
        unsigned v = (unsigned)kstrtoul(f[IDS], 0, 16), d = (unsigned)kstrtoul(f[IDS] + 5, 0, 16);
        if (!names) p_printf("%s %02x%02x: %s", f[WHERE], c, s, f[IDS]);
        else {
            const char *vn = vendor_name(v), *dn = device_name(v, d);
            p_printf("%s %s", f[WHERE], class_name(c, s));
            if (numbers) p_printf(" [%02x%02x]", c, s);
            if (vn) p_printf(": %s ", vn);
            else p_printf(": Vendor %04x ", v);
            if (dn) p_printf("%s", dn);
            else p_printf("Device %04x", d);
            p_printf(" [%s]", f[IDS]);
        }
        if (strcmp(f[REVISION], "00")) p_printf(" (rev %s)", f[REVISION]);
        if (numbers && strcmp(f[INTERFACE], "00")) p_printf(" (prog-if %s)", f[INTERFACE]);
        p_printf("\n");
        if (more) verbose(f);
    }
    return 0;
}
