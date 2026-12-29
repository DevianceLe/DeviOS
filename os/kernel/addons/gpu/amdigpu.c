/* amdigpu.c -- the add-on amdigpu, the graphics built into AMD's Ryzen 7000/9000 processors (Raphael,
 * Granite Ridge, Fire Range: 1002:164e, 1002:13c0).  Laptops with a Ryzen 9 9955HX show their panel through it: the
 * firmware's picture at 0x7fa10000000 is its BAR0, and the NVIDIA chip says "the screen is shown by 69:00.0" (docs/nvidia.md,
 * "The Radeon of the Ryzen 9955HX").
 *
 * WHAT IT DOES TODAY: it looks and writes nothing that changes the chip (step 1 of docs/amdigpu.md).  Every later step (page flips
 * on DCN 3.1.5, copies by SDMA 5.2.6) needs the chip's own map of its blocks, which nobody has read yet:
 *   - the IP discovery table: the block list with each block's version and register bases (the top 64 KiB of the chip's memory,
 *     read through the MM_INDEX/MM_DATA window: BAR0 lies above 512 GiB there, mapped only where the picture is), its checksum;
 *   - the GC table (shader engines, work-group processors, render back-ends);
 *   - the PSP's state (whether its secure OS runs: SDMA's and the GFX engine's firmware go in through it);
 *   - where the screen the core draws lies in its windows.
 * "amdigpu: " lines and /proc/amdigpu.  The only registers written are MM_INDEX and MM_INDEX_HI (the window's address).
 * Off with amdigpu=off or /etc/devios/amdigpu.off; /etc/devios/amdigpu.try is written before the look and removed after it, so a look
 * that hung the machine is not tried again until that file is removed.
 *
 * Borrowed: the fixed register numbers used before the table is read (mmMM_INDEX 0x0, mmMM_DATA 0x1, mmMM_INDEX_HI 0x6,
 * mmRCC_CONFIG_MEMSIZE 0xde3, mmMP0_SMN_C2PMSG_33 0x16061), the table's layout (discovery.h) and the block numbers (soc15_hw_ip.h)
 * of Linux's amdgpu driver (drivers/gpu/drm/amd/amdgpu/amdgpu_discovery.c, include/discovery.h; MIT licence, Copyright Advanced Micro
 * Devices, Inc.), written down from what is known of them (no copy of those files is on this machine); the add-on checks the
 * table's signature and checksum before it believes any of it.  No amdgpu code was copied.  LICENSES.md marks it.
 *
 * One C source per module (module.h). */
#include "module.h"
#include "klib.h"
#include "debug.h"
#include "pci.h"
#include "vga.h"
#include "vfs.h"
#include "clock.h"
#include "task.h"
#include "ptext.h"
#include "fbinfo.h"
#ifdef AI_SIM
static const struct fb_info *ais_fb_info(void);
static const struct fb_info *ai_fbinfo(void) { return ais_fb_info(); }
#else
static const struct fb_info *ai_fbinfo(void) { return fb_info(); }
#endif

#define AI_MM_INDEX        0x0000u
#define AI_MM_DATA         0x0004u
#define AI_MM_INDEX_HI     0x0018u
#define AI_CONFIG_MEMSIZE  (0xDE3u * 4)          /* MiB of the chip's memory (the carve-out on these) */
#define AI_MP0_BASE_DW     0x16000u              /* MP0's register base, as mmMP0_SMN_C2PMSG_33 = 0x16061 implies */
#define AI_C2PMSG(n)       ((AI_MP0_BASE_DW + 0x40u + (uint32_t)(n)) * 4)
#define AI_DISC_OFFSET     0x10000u              /* the table: 64 KiB below the memory's end */
#define AI_DISC_MAX        0x10000u

#define AI_BIN_SIG         0x28211407u
#define AI_IPD_SIG         0x53445049u           /* "IPDS" */
#define AI_GC_SIG          0x00004347u           /* "GC" */

struct ai {
    const struct pci_dev *pd;
    volatile uint32_t *mmio;
    uint32_t mmio_size, memsize_mb;
    uint8_t *bin;
    uint32_t bin_len;
    int ok;                                       /* the table read and checked */
    uint32_t mp0_base;                            /* dwords, from the table (MP0 instance 0, segment 0) */
};
static struct ai a;
static struct module *ai_self;

/* ------------------------------------------------------------ the log */
#define AI_INFO_CAP 8192
static char *ai_info;
static int ai_info_len;

static void ai_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void ai_log(const char *fmt, ...)
{
    char line[256];
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    kvsnprintf(line, sizeof line, fmt, ap);
    __builtin_va_end(ap);
    klog(KLOG_INFO, "amdigpu: %s", line);
    if (!ai_info) ai_info = kmalloc(AI_INFO_CAP);
    int n = (int)strlen(line);
    if (ai_info && ai_info_len + n + 2 < AI_INFO_CAP) {
        memcpy(ai_info + ai_info_len, line, (size_t)n);
        ai_info_len += n;
        ai_info[ai_info_len++] = '\n';
        ai_info[ai_info_len] = 0;
    }
}

/* ------------------------------------------------------------ registers */
#ifdef AI_SIM
static uint32_t ais_rd(uint32_t off);
static void ais_wr(uint32_t off, uint32_t v);
static uint32_t rd(uint32_t off) { return off < a.mmio_size ? ais_rd(off) : 0xFFFFFFFFu; }
static void wr(uint32_t off, uint32_t v) { if (off < a.mmio_size) ais_wr(off, v); }
#else
static uint32_t rd(uint32_t off) { return off < a.mmio_size ? a.mmio[off >> 2] : 0xFFFFFFFFu; }
static void wr(uint32_t off, uint32_t v) { if (off < a.mmio_size) a.mmio[off >> 2] = v; }
#endif

/* n bytes of the chip's memory from pos (a multiple of 4), through the MM_INDEX/MM_DATA window, as amdgpu_device_mm_access */
static void mm_read(uint64_t pos, uint32_t *buf, uint32_t n)
{
    uint32_t hi = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < n / 4; i++, pos += 4) {
        wr(AI_MM_INDEX, ((uint32_t)pos) | 0x80000000u);
        if ((uint32_t)(pos >> 31) != hi) { hi = (uint32_t)(pos >> 31); wr(AI_MM_INDEX_HI, hi); }
        buf[i] = rd(AI_MM_DATA);
    }
}

/* ------------------------------------------------------------ the table */
static const struct { uint16_t id; const char *name; } ai_names[] = {
    { 1, "MP1 (SMU)" }, { 2, "MP2" }, { 3, "THM" }, { 4, "SMUIO" }, { 5, "FUSE" }, { 6, "CLKA" }, { 7, "PWR" }, { 11, "GC" },
    { 12, "VCN" }, { 13, "AUDIO_AZ" }, { 14, "ACP" }, { 15, "DCI" }, { 16, "DCO" }, { 17, "XDMA" }, { 18, "DCEAZ" }, { 24, "IOHC" },
    { 28, "L2IMU" }, { 34, "MMHUB" }, { 35, "ATHUB" }, { 40, "OSSSYS" }, { 41, "HDP" }, { 42, "SDMA0" }, { 43, "SDMA1" },
    { 44, "ISP" }, { 46, "DF" }, { 47, "CLKB" }, { 48, "FCH" }, { 68, "SDMA2" }, { 69, "SDMA3" }, { 70, "PCIE" }, { 91, "LSDMA" },
    { 108, "NBIF" }, { 150, "UMC" }, { 170, "USB" }, { 255, "MP0 (PSP)" }, { 271, "DCN (DMU)" }, { 272, "DIO" }, { 274, "DAZ" },
};

static const char *ai_name(uint16_t id)
{
    for (unsigned i = 0; i < sizeof ai_names / sizeof ai_names[0]; i++) if (ai_names[i].id == id) return ai_names[i].name;
    return "";
}

static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

/* 0: the table read, checked and logged */
static int ai_table(void)
{
    a.memsize_mb = rd(AI_CONFIG_MEMSIZE);
    if (!a.memsize_mb || a.memsize_mb == 0xFFFFFFFFu || a.memsize_mb > 0x100000u) {
        ai_log("table: not read: the chip says %u MiB of memory (RCC_CONFIG_MEMSIZE %08x); Linux then reads it from ACPI (not done)",
               a.memsize_mb, a.memsize_mb);
        return -1;
    }
    uint64_t pos = ((uint64_t)a.memsize_mb << 20) - AI_DISC_OFFSET;
    a.bin = kmalloc(AI_DISC_MAX);
    if (!a.bin) { ai_log("table: no memory"); return -1; }
    uint64_t t0 = clock_us();
    mm_read(pos, (uint32_t *)a.bin, 256);
    uint32_t sig = le32(a.bin);
    uint16_t vmaj = le16(a.bin + 4), vmin = le16(a.bin + 6), csum = le16(a.bin + 8), size = le16(a.bin + 10);
    if (sig != AI_BIN_SIG || size < 12 + 6 * 8) {
        ai_log("table: not there: memory %u MiB, at %llx the words %08x %08x %08x (the signature is %08x)", a.memsize_mb,
               (unsigned long long)pos, sig, le32(a.bin + 4), le32(a.bin + 8), AI_BIN_SIG);
        return -1;
    }
    a.bin_len = size;
    mm_read(pos, (uint32_t *)a.bin, (size + 3u) & ~3u);
    uint16_t sum = 0;
    for (uint32_t i = 10; i < size; i++) sum = (uint16_t)(sum + a.bin[i]);
    ai_log("table: version %u.%u, %u bytes at %llx of %u MiB, checksum %04x %s (read in %llu us)", vmaj, vmin, size, (unsigned long long)pos,
           a.memsize_mb, csum, sum == csum ? "right" : "WRONG", (unsigned long long)(clock_us() - t0));
    if (sum != csum) {
        ai_log("table: the checksum is %04x, the table says %04x: not believed", sum, csum);
        return -1;
    }
    /* table_list[6]: { offset, checksum, size, padding } from byte 12 */
    uint16_t ipd = le16(a.bin + 12), gc = le16(a.bin + 12 + 8);
    if (ipd + 80u > size || le32(a.bin + ipd) != AI_IPD_SIG) {
        ai_log("table: no IP list at %u (%08x)", ipd, ipd + 4u <= size ? le32(a.bin + ipd) : 0);
        return -1;
    }
    const uint8_t *ih = a.bin + ipd;
    uint16_t iver = le16(ih + 4), ndies = le16(ih + 12);
    int b64 = iver >= 4 && (ih[78] & 1);
    ai_log("ip list: version %u, %u dies, base addresses %s bits", iver, ndies, b64 ? "64" : "32");
    if (ndies > 16) ndies = 16;
    for (int d = 0; d < ndies; d++) {
        uint16_t doff = le16(ih + 14 + d * 4 + 2);
        if (doff + 4u > size) { ai_log("die %d: past the table (%u)", d, doff); return -1; }
        uint16_t nips = le16(a.bin + doff + 2);
        uint32_t o = doff + 4u;
        ai_log("die %u: %u blocks", le16(a.bin + doff), nips);
        for (int i = 0; i < nips; i++) {
            if (o + 8 > size) { ai_log("die %d: block %d past the table", d, i); return -1; }
            const uint8_t *ip = a.bin + o;
            uint16_t hw = le16(ip);
            uint8_t inst = ip[2], nb = ip[3], maj = ip[4], min = ip[5], rev = ip[6], var = ip[7];
            uint32_t bsz = b64 ? 8u : 4u;
            if (o + 8 + nb * bsz > size) { ai_log("die %d: block %d's addresses past the table", d, i); return -1; }
            char bases[120];
            int bl = 0;
            bases[0] = 0;
            for (int b = 0; b < nb && bl < (int)sizeof bases - 20; b++) {
                uint64_t v = b64 ? ((uint64_t)le32(ip + 8 + b * 8) | (uint64_t)le32(ip + 12 + b * 8) << 32) : le32(ip + 8 + b * 4);
                bl += ksnprintf(bases + bl, sizeof bases - (size_t)bl, "%s%llx", b ? " " : "", (unsigned long long)v);
            }
            if (hw == 255 && inst == 0 && nb) a.mp0_base = le32(ip + 8);
            ai_log("  %s hw %u #%u: %u.%u.%u%s, bases %s", ai_name(hw)[0] ? ai_name(hw) : "?", hw, inst, maj, min, rev,
                   var & 0xF0 ? " (variant)" : (var & 0x0F) && iver < 3 ? " (harvested)" : "", bases[0] ? bases : "-");
            o += 8 + nb * bsz;
        }
    }
    if (gc && gc + 24u <= size && le32(a.bin + gc) == AI_GC_SIG) {
        const uint8_t *g = a.bin + gc;
        ai_log("gc table: version %u.%u: %u shader engines, %u+%u work-group processors per shader array, %u render back-ends per engine, %u L2 slices",
               le16(g + 4), le16(g + 6), le32(g + 12), le32(g + 16), le32(g + 20), gc + 28u <= size ? le32(g + 24) : 0,
               gc + 32u <= size ? le32(g + 28) : 0);
    } else if (gc) ai_log("gc table: not recognised at %u (%08x)", gc, gc + 4u <= size ? le32(a.bin + gc) : 0);
    a.ok = 1;
    return 0;
}

/* ------------------------------------------------------------ the look */
#define AI_OFF "/etc/devios/amdigpu.off"
#define AI_TRY "/etc/devios/amdigpu.try"

static int ai_file_there(const char *p)
{
    struct vfs_stat st;
    return vfs_stat(p, &st) == 0;
}

static void ai_look(void *arg)
{
    (void)arg;
    task_sleep_ms(1500);
    const struct pci_dev *d = a.pd;
    if (!d) return;
    ai_log("found %02x:%02x.%d %04x:%04x rev %02x, subsystem %04x:%04x", d->bus, d->dev, d->fn, d->vendor, d->device, d->revision,
           d->subsys_vendor, d->subsys_id);
    for (int b = 0; b < 6; b++)
        if (d->bar_size[b]) ai_log("BAR%d: %s %llx, %llu KiB", b, d->bar_io[b] ? "io" : "mem", (unsigned long long)d->bar[b],
                                    (unsigned long long)(d->bar_size[b] >> 10));
    const struct fb_info *fi = ai_fbinfo();            /* devios.efi's picture above 4 GiB (whether or not the core could map it) */
    uint64_t fb = (uint64_t)(uintptr_t)vga_fb(), hi = fi ? fi->base : 0;
    uint64_t pic = hi ? hi : fb;
    int in0 = d->bar_size[0] && pic >= d->bar[0] && pic < d->bar[0] + d->bar_size[0];
    ai_log("screen: %dx%d, the picture at %llx%s%s", vga_w, vga_h, (unsigned long long)pic, hi ? " (above 4 GiB, devios.efi's)" : "",
           in0 ? ", inside BAR0: this chip shows it" : ", not in this chip's BAR0");
    if (in0) ai_log("screen: %llu MiB into BAR0", (unsigned long long)((pic - d->bar[0]) >> 20));
    int mb = -1;
    for (int b = 0; b < 6; b++)                       /* the registers: the 512 KiB memory BAR (BAR5 on these) */
        if (!d->bar_io[b] && d->bar_size[b] >= 0x80000 && d->bar_size[b] <= 0x100000 && d->bar[b] < 0x100000000ull) mb = b;
    if (mb < 0) { ai_log("registers: no BAR of 512 KiB-1 MiB below 4 GiB; nothing read"); return; }
    if (ai_file_there(AI_TRY)) {
        ai_log("off: the last look did not finish (%s was left); not again until it is removed", AI_TRY);
        return;
    }
    static const char msg[] = "amdigpu was reading the chip's table; removed when it finished\n";
    if (vfs_write_all(AI_TRY, msg, sizeof msg - 1) < 0) ai_log("guard: %s could not be written; going on", AI_TRY);
    pci_enable(d, PCI_EN_MEM);
    a.mmio = (volatile uint32_t *)pci_map_bar(d, mb);
    a.mmio_size = (uint32_t)d->bar_size[mb];
    if (!a.mmio) { ai_log("registers: BAR%d could not be mapped", mb); vfs_unlink(AI_TRY); return; }
    ai_log("registers: BAR%d; IFWI %s (C2PMSG_33 %08x)", mb, rd((0x16061u) * 4) & 0x80000000u ? "done" : "not done",
           rd(0x16061u * 4));
    ai_table();
    uint32_t mp0 = a.mp0_base ? a.mp0_base : AI_MP0_BASE_DW;
    if (mp0 != AI_MP0_BASE_DW) {                  /* only the mailbox the fixed numbers already read: no register a guess would hit */
        ai_log("psp: the table puts MP0 at %x, not at the %x of the fixed numbers: its mailbox is not read", mp0, AI_MP0_BASE_DW);
        vfs_unlink(AI_TRY);
        ai_log("done: nothing on the chip was changed; the screen is the firmware's picture, the CPU copies into it (docs/amdigpu.md)");
        return;
    }
    uint32_t sos = rd((mp0 + 0x40u + 81u) * 4), ring = rd((mp0 + 0x40u + 64u) * 4);
    ai_log("psp: MP0 at %x%s; secure OS %s (C2PMSG_81 %08x), ring answer C2PMSG_64 %08x, C2PMSG_35 %08x", mp0,
           a.mp0_base ? " (the table's)" : " (the fixed one: no table)", sos ? "running" : "not running", sos, ring,
           rd((mp0 + 0x40u + 35u) * 4));
    vfs_unlink(AI_TRY);
    ai_log("done: nothing on the chip was changed; the screen is the firmware's picture, the CPU copies into it (docs/amdigpu.md)");
}

/* ------------------------------------------------------------ /proc/amdigpu */
static void ai_text(struct ptext *t)
{
    ptext_printf(t, "%s", ai_info ? ai_info : "no AMD Ryzen graphics looked at\n");
}
static struct ptext_file ai_file = { "/proc/amdigpu", ai_text, 0, 0, 0 };

/* ------------------------------------------------------------ the module */
static char ai_fcmd[256];
static int ai_switched_off(void)
{
    const char *k = kcmdline_get("amdigpu");
    if (k && !strcmp(k, "off")) return 1;
    void *data = 0;
    size_t len = 0;
    if (!vfs_read_all("/etc/devios/cmdline", &data, &len, 4096) && data) {
        if (len >= sizeof ai_fcmd) len = sizeof ai_fcmd - 1;
        memcpy(ai_fcmd, data, len);
        ai_fcmd[len] = 0;
        kmfree(data);
        for (const char *p = ai_fcmd; (p = strstr(p, "amdigpu=off")); p++)
            if ((p == ai_fcmd || p[-1] == ' ' || p[-1] == '\n') && (!p[11] || p[11] == ' ' || p[11] == '\n' || p[11] == '\r')) return 1;
    }
    return ai_file_there(AI_OFF);
}

static int ai_registered;
static int amdigpu_probe(struct module *self, const struct pci_dev *d)
{
    (void)self;
    if (d->vendor != 0x1002 || (d->device != 0x13C0 && d->device != 0x164E) || d->class_code != 3) return -ENODEV;
    if (a.pd) return -EBUSY;
    if (ai_switched_off()) { ai_log("off (amdigpu=off or %s)", AI_OFF); return -ENODEV; }
    memset(&a, 0, sizeof a);
    a.pd = d;
    if (!ai_registered) { ai_registered = 1; ptext_add(&ai_file, ai_self); }
    if (mod_task_spawn(ai_self, "amdigpu", ai_look, 0, 0) < 0) ai_look(0);
    return 0;
}

static int amdigpu_init(struct module *self)
{
    ai_self = self;
    return 0;
}

static void ai_stop(void)
{
    kmfree(a.bin);
    a.bin = 0;
    a.pd = 0;
}

static void amdigpu_remove(struct module *self, const struct pci_dev *d, int handover)
{
    (void)self; (void)d; (void)handover;
    ai_stop();
}

static void amdigpu_exit(struct module *self, int handover)
{
    (void)self; (void)handover;
    ai_stop();
    kmfree(ai_info);
    ai_info = 0;
    ai_info_len = 0;
}

MOD_INFO_BEGIN("amdigpu", "0.1", "AMD Ryzen 7000/9000 graphics: a look at its block table")
    .depends = "",
    .npci = 2, .pci = { { 0x1002, 0x13C0, 0x03, MOD_ANY_CLASS, 0 }, { 0x1002, 0x164E, 0x03, MOD_ANY_CLASS, 0 } },
    .init = amdigpu_init, .exit = amdigpu_exit, .probe = amdigpu_probe, .remove = amdigpu_remove,
MOD_INFO_END
