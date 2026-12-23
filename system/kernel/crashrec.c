/* crashrec.c -- crash reports that survive the restart.
 *
 * A kernel panic (panic.c, the watchdog's included) saves its report -- the
 * panic text, the registers, the backtrace and the log lines before it, as
 * the last CR_LINES log lines -- in up to two places, both written from the
 * panic path without locks, the heap or a filesystem:
 *
 *   RAM   CR_RAM_BASE (4 GiB), when the BIOS map has usable RAM there: mem.c
 *         keeps [4 GiB, +CR_RAM_LEN) out of its arenas (crashrec_ram_reserve).
 *         Page 0 is the canary: every boot writes its boot id there, and the
 *         next boot logs whether it was still there ("crashrec: RAM was kept
 *         across the restart" or "... was not kept"), so a machine's log says
 *         whether its firmware keeps RAM.  The record starts at +4 KiB;
 *         the caches are written back (wbinvd) before the restart.
 *   disk  LBA CR_LBA (65280), CR_SECTORS (128) sectors, on the AHCI drive an
 *         installed system booted from, only with layout 2 (every partition
 *         at LBA 65536 or later: the boot area's free stretch between slot B,
 *         which ends by LBA 61456, and the boot-control sector at 65535).
 *         One polled write and a FLUSH CACHE (ahci_panic_write).
 *
 * The next boot (crashrec_init, after the disks and the root) logs a saved
 * other line -- keeps it in /var/log/devios-crash.txt on an installed system,
 * the test tools take that string as this boot's own panic).  A record is one
 * 512-byte header and the text:
 *   +0 "DVCRASH1", +8 u32 text bytes, +12 u32 text check (FNV-1a),
 *   +16 u32 uptime ms, +20 u32 build number, +24 char build[24],
 *   +48 u64 boot id, +56 char what[200], +508 u32 header check (FNV-1a of +0..+507).
 * Cmdline: crashrec=0 (neither), crashrec.ram=0, crashrec.disk=0.
 * Markers: "crashrec: ...", "panic: previous boot: ...". */
#include <stdint.h>
#include "crashrec.h"
#include "blk.h"
#include "klib.h"
#include "debug.h"
#include "debug_int.h"     /* klog_tail */
#include "clock.h"
#include "vfs.h"

int blk_booted_from_disk(void);                 /* blk.c (disk_int.h) */
int ahci_panic_write(blk_dev *d, uint64_t lba, uint32_t count, const void *buf);   /* ahci.c */

#define CR_MAGIC    "DVCRASH1"
#define CN_MAGIC    "DVCANRY1"
#define CR_BYTES    (CR_SECTORS * 512u)
#define CR_TEXT     (CR_BYTES - 512u)
#define CR_LINES    240

struct cr_hdr {
    char     magic[8];
    uint32_t len, tcheck, up_ms, number;
    char     build[24];
    uint64_t boot_id;
    char     what[200];
    uint8_t  pad[508 - 256];
    uint32_t hcheck;
};

struct cn_page {                                /* the canary (RAM page 0) */
    char     magic[8];
    uint64_t boot_id;
    char     build[24];
    uint32_t check;
};

static uint64_t ram_base;                       /* 0: no RAM area */
static uint64_t boot_id;
static blk_dev *cr_disk;                        /* the drive the panic path may write */
static int use_ram = 1, use_disk = 1, saved;
static uint8_t rec[CR_BYTES] __attribute__((aligned(4096)));
static char lines[CR_LINES][160];

static uint32_t fnv(const void *p, size_t n)
{
    const uint8_t *b = p;
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 16777619u; }
    return h;
}

void crashrec_ram_reserve(uint64_t base)
{
    ram_base = base;
}

static int hdr_ok(const struct cr_hdr *h)
{
    if (memcmp(h->magic, CR_MAGIC, 8) || h->len > CR_TEXT) return 0;
    if (fnv(h, 508) != h->hcheck) return 0;
    return fnv((const uint8_t *)h + 512, h->len) == h->tcheck;
}

/* ------------------------------------------------------------- the panic */
void crashrec_panic_save(const char *what)
{
    if (saved || (!ram_base && !cr_disk)) return;
    saved = 1;
    struct cr_hdr *h = (struct cr_hdr *)rec;
    char *t = (char *)rec + 512;
    memset(rec, 0, 512);
    int n = klog_tail(lines, CR_LINES);
    uint32_t len = 0;
    for (int i = 0; i < n; i++) {
        size_t l = strlen(lines[i]);
        if (len + l + 1 > CR_TEXT) break;
        memcpy(t + len, lines[i], l);
        len += (uint32_t)l;
        t[len++] = '\n';
    }
    memcpy(h->magic, CR_MAGIC, 8);
    h->len = len;
    h->tcheck = fnv(t, len);
    h->up_ms = clock_tsc_hz() ? (uint32_t)clock_ms() : 0;
    h->number = (uint32_t)(debug_build_number() > 0 ? debug_build_number() : 0);
    strlcpy(h->build, debug_build_id(), sizeof h->build);
    h->boot_id = boot_id;
    strlcpy(h->what, what ? what : "?", sizeof h->what);
    h->hcheck = fnv(h, 508);
    uint32_t sectors = (512 + len + 511) / 512;
    if (ram_base && use_ram) {
        memcpy((void *)(uintptr_t)(ram_base + 4096), rec, (size_t)sectors * 512);
        __asm__ volatile ("wbinvd" ::: "memory");          /* a warm restart does not write the caches back */
        klog(KLOG_EMERG, "crashrec: the report is saved in RAM (%u lines)", (unsigned)n);
    }
    if (cr_disk && use_disk) {
        int rc = ahci_panic_write(cr_disk, CR_LBA, sectors, rec);
        if (rc) klog(KLOG_EMERG, "crashrec: the report could not be written to /dev/%s: %s", cr_disk->name, kstrerror(rc));
        else klog(KLOG_EMERG, "crashrec: the report is saved on /dev/%s at LBA %u", cr_disk->name, CR_LBA);
    }
}

/* --------------------------------------------------------------- at boot */
static char prev[200];
const char *crashrec_prev(void) { return prev; }

static void report(const struct cr_hdr *h, const char *where)
{
    const char *t = (const char *)h + 512;
    char bl[48];
    ksnprintf(prev, sizeof prev, "%.199s", h->what);
    if (h->number) ksnprintf(bl, sizeof bl, "DeviOS Build %u (%.24s)", h->number, h->build);
    else ksnprintf(bl, sizeof bl, "build %.24s", h->build);
    klog(KLOG_ERR, "panic: previous boot: %s crashed after %u s (the report was kept %s): %.200s", bl,
         h->up_ms / 1000, where, h->what);
    for (uint32_t o = 0; o < h->len;) {
        uint32_t e = o;
        char l[200];
        while (e < h->len && t[e] != '\n') e++;
        ksnprintf(l, sizeof l, "%.*s", (int)(e - o), t + o);

        for (char *k = l; (k = strstr(k, "kernel: PANIC")); k += 13) k[6] = '-';
        klog(KLOG_ERR, "panic: previous boot: %s", l);
        o = e + 1;
    }
    klog(KLOG_ERR, "panic: previous boot: end of the report");
    if (blk_booted_from_disk()) {
        vfs_mkdir_p("/var/log", 0755);
        if (!vfs_write_all("/var/log/devios-crash.txt", t, h->len))
            klog(KLOG_NOTICE, "crashrec: the report is in /var/log/devios-crash.txt");
    }
}

static blk_dev *boot_disk(void)
{
    for (int i = 0; i < blk_count(); i++) {
        blk_dev *b = blk_get(i);
        if ((b->flags & BLK_BOOT) && !b->parent) return b;
    }
    return 0;
}

/* the installed drive's crash area, if it has one (layout 2, AHCI) */
static void disk_init(uint8_t *buf)
{
    blk_dev *d = boot_disk();
    if (!use_disk || !blk_booted_from_disk() || !d || d->bus != BLK_BUS_AHCI || d->sector_size != 512 ||
        d->sectors <= CR_PART_MIN)
        return;
    if (blk_read(d, 0, 1, buf) || buf[510] != 0x55 || buf[511] != 0xAA) return;
    for (int i = 0; i < 4; i++) {
        const uint8_t *e = buf + 446 + 16 * i;
        uint32_t start = (uint32_t)e[8] | (uint32_t)e[9] << 8 | (uint32_t)e[10] << 16 | (uint32_t)e[11] << 24;
        if (e[4] && start < CR_PART_MIN) {
            klog(KLOG_INFO, "crashrec: /dev/%s has no layout-2 boot area: crash reports go to RAM only", d->name);
            return;
        }
    }
    struct cr_hdr *h = (struct cr_hdr *)buf;
    if (blk_read(d, CR_LBA, CR_SECTORS, buf)) return;
    if (hdr_ok(h)) {
        int dup = ram_base && !memcmp((const void *)(uintptr_t)(ram_base + 4096), h, 64);   /* already said from RAM */
        if (!dup) report(h, "on the disk");
        memset(buf, 0, 512);
        int rc = blk_allow_write(d, "root");
        if (!rc) rc = blk_write(d, CR_LBA, 1, buf);
        if (rc) klog(KLOG_WARN, "crashrec: could not clear the report on /dev/%s: %s", d->name, kstrerror(rc));
    }
    cr_disk = d;
}

void crashrec_init(void)
{
    if (kcmdline_int("crashrec", 1) == 0) {
        klog(KLOG_INFO, "crashrec: off (crashrec=0)");
        ram_base = 0;
        return;
    }
    use_ram = kcmdline_int("crashrec.ram", 1) != 0;
    use_disk = kcmdline_int("crashrec.disk", 1) != 0;
    boot_id = clock_tsc() ^ (uint64_t)clock_ms() << 40 ^ 0x9E3779B97F4A7C15ull;
    if (ram_base) {
        struct cn_page *c = (struct cn_page *)(uintptr_t)ram_base;
        struct cr_hdr *h = (struct cr_hdr *)(uintptr_t)(ram_base + 4096);
        int kept = !memcmp(c->magic, CN_MAGIC, 8) && fnv(c, 40) == c->check;
        if (kept) klog(KLOG_INFO, "crashrec: RAM was kept across the restart (the last boot ran build %.24s)", c->build);
        else klog(KLOG_INFO, "crashrec: RAM was not kept across the restart (or this is a cold start)");
        if (hdr_ok(h)) report(h, "in RAM");
        else memset(h, 0, 64);
        memcpy(c->magic, CN_MAGIC, 8);
        c->boot_id = boot_id;
        strlcpy(c->build, debug_build_id(), sizeof c->build);
        c->check = fnv(c, 40);
    }
    uint8_t *buf = kmalloc(CR_BYTES);
    if (buf) {
        disk_init(buf);
        kmfree(buf);
    }
    if (ram_base) memset((void *)(uintptr_t)(ram_base + 4096), 0, 512);   /* reported: gone */
    klog(KLOG_INFO, "crashrec: a panic's report goes to %s%s%s", ram_base && use_ram ? "RAM at 4 GiB" : "",
         ram_base && use_ram && cr_disk ? " and " : "", cr_disk ? "the disk (LBA 65280)" : (ram_base && use_ram ? "" : "nowhere"));
}
