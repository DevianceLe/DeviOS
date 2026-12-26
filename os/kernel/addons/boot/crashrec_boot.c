/* crashrec_boot.c -- the crash reports, the start's half: log and
 * clear what the last boot saved, and find where this boot may save one.
 * crashrec.c (in the core) has the formats and the panic's half.  A part of
 * the add-on panic.ko (panic_mod.c); the core calls it once
 * the root is mounted (panic.c: crashrec_init). */
#include "crashrec.h"
#include "blk.h"
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "vfs.h"
#include "bootdev.h"

int blk_booted_from_disk(void);                 /* blk.c (disk_int.h) */

static int hdr_ok(const struct cr_hdr *h)
{
    if (memcmp(h->magic, CR_MAGIC, 8) || h->len > CR_TEXT) return 0;
    if (crashrec_fnv(h, 508) != h->hcheck) return 0;
    return crashrec_fnv((const uint8_t *)h + 512, h->len) == h->tcheck;
}

static void report(const struct cr_hdr *h, const char *where)
{
    const char *t = (const char *)h + 512;
    char bl[48];
    ksnprintf(crashrec_st.prev, sizeof crashrec_st.prev, "%.199s", h->what);
    if (h->number) ksnprintf(bl, sizeof bl, "DeviOS Build %u (%.24s)", h->number, h->build);
    else ksnprintf(bl, sizeof bl, "build %.24s", h->build);
    klog(KLOG_ERR, "panic: previous boot: %s crashed after %u s (the report was kept %s): %.200s", bl,
         h->up_ms / 1000, where, h->what);
    for (uint32_t o = 0; o < h->len;) {
        uint32_t e = o;
        char l[200];
        while (e < h->len && t[e] != '\n') e++;
        ksnprintf(l, sizeof l, "%.*s", (int)(e - o), t + o);
        /* the release tool and the test tools take "kernel: PANIC" as this boot's own panic */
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

/* on a drive shared with others the crash area is in our boot partition.  A panic writes past the block
 * layer, to the drive's own driver, which knows only the whole drive: crashrec.c in the core gets this stand-in for it,
 * which adds the partition's start and lets nothing out of the crash area */
static blk_dev part_dev, *part_of;
static int part_panic_write(blk_dev *d, uint64_t lba, uint32_t count, const void *buf)
{
    (void)d;
    if (lba != CR_LBA || count > CR_SECTORS || !part_dev.start_lba) return -EINVAL;
    return part_of->ops->panic_write(part_of, part_dev.start_lba + lba, count, buf);
}
static const struct blk_ops part_ops = { .panic_write = part_panic_write };

/* the installed drive's crash area, if it has one (layout 2, a driver with a panic write: AHCI) */
static void disk_init(uint8_t *buf)
{
    blk_dev *d = boot_disk();
    if (crashrec_st.no_disk || !blk_booted_from_disk() || !d || !d->ops->panic_write || d->sector_size != 512 ||
        d->sectors <= CR_PART_MIN)
        return;
    blk_dev *disk = d;
    if (area_info()) {
        char why[160];
        if (!(d = boot_part(why, sizeof why))) {
            klog(KLOG_WARN, "crashrec: %s", why);
            return;
        }
        part_of = disk;
        part_dev = *d;
        part_dev.ops = &part_ops;
        disk = &part_dev;
    } else if (blk_read(d, 0, 1, buf) || buf[510] != 0x55 || buf[511] != 0xAA) return;
    for (int i = 0; i < 4 && !d->parent; i++) {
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
        int dup = crashrec_st.ram_base && !memcmp((const void *)(uintptr_t)(crashrec_st.ram_base + 4096), h, 64);   /* already said from RAM */
        if (!dup) report(h, "on the disk");
        memset(buf, 0, 512);
        int rc = blk_allow_write(d, "root");
        if (!rc) rc = blk_write(d, CR_LBA, 1, buf);
        if (rc) klog(KLOG_WARN, "crashrec: could not clear the report on /dev/%s: %s", d->name, kstrerror(rc));
    }
    crashrec_st.disk = disk;
}

static void crashrec_boot(void)
{
    if (kcmdline_int("crashrec", 1) == 0) {
        klog(KLOG_INFO, "crashrec: off (crashrec=0)");
        crashrec_st.ram_base = 0;
        return;
    }
    crashrec_st.no_ram = kcmdline_int("crashrec.ram", 1) == 0;
    crashrec_st.no_disk = kcmdline_int("crashrec.disk", 1) == 0;
    crashrec_st.boot_id = clock_tsc() ^ (uint64_t)clock_ms() << 40 ^ 0x9E3779B97F4A7C15ull;
    if (crashrec_st.ram_base) {
        struct cn_page *c = (struct cn_page *)(uintptr_t)crashrec_st.ram_base;
        struct cr_hdr *h = (struct cr_hdr *)(uintptr_t)(crashrec_st.ram_base + 4096);
        int kept = !memcmp(c->magic, CN_MAGIC, 8) && crashrec_fnv(c, 40) == c->check;
        if (kept) klog(KLOG_INFO, "crashrec: RAM was kept across the restart (the last boot ran build %.24s)", c->build);
        else klog(KLOG_INFO, "crashrec: RAM was not kept across the restart (or this is a cold start)");
        if (hdr_ok(h)) report(h, "in RAM");
        else memset(h, 0, 64);
        memcpy(c->magic, CN_MAGIC, 8);
        c->boot_id = crashrec_st.boot_id;
        strlcpy(c->build, debug_build_id(), sizeof c->build);
        c->check = crashrec_fnv(c, 40);
    }
    uint8_t *buf = kmalloc(CR_BYTES);
    if (buf) {
        disk_init(buf);
        kmfree(buf);
    }
    if (crashrec_st.ram_base) memset((void *)(uintptr_t)(crashrec_st.ram_base + 4096), 0, 512);   /* reported: gone */
    int ram = crashrec_st.ram_base && !crashrec_st.no_ram;
    klog(KLOG_INFO, "crashrec: a panic's report goes to %s%s%s", ram ? "RAM at 4 GiB" : "", ram && crashrec_st.disk ? " and " : "",
         crashrec_st.disk ? "the disk (LBA 65280)" : ram ? "" : "nowhere");
}
