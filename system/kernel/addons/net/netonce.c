/* netonce.c -- (part of the module net.ko: netmod.h) "network boot once" (netonce.h, docs/network-boot-once.md).
 *
 * The OS side of a one-time network boot on a drive-first BIOS: the request
 * in the boot drive's boot-control sector (LBA 65535), /proc/netonce for the
 * ring-3 `reboot --network` and `netboot-once` (user/hwinfo/), the remote
 * console's "reboot-net" (net_if.c),
 * and the log line for a boot whose request did not reach the network
 * (stage 2 leaves BI_NETONCE and the reason in the boot-info block).
 *
 * Writes go through the block layer's write gate as "root": open only on the
 * drive this installed system booted from (blk.h, case 2).  A network or
 * MEMDISK boot, an older drive (partition 1 at LBA 2048) and a drive whose
 * stage 2 predates this are refused with a reason; nothing is written.
 */
#include <stdint.h>
#include "netonce.h"
#include "blk.h"
#include "bootinfo.h"
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "task.h"
#include "net.h"            /* power_request, net_flush */
#include "vfs.h"            /* vfs_sync */

int blk_booted_from_disk(void);                 /* blk.c (disk_int.h) */

static const char *const via_names[3] = { "auto", "rom", "int18" };

int netonce_via_parse(const char *s)
{
    for (int i = 0; i < 3; i++)
        if (s && !strcmp(s, via_names[i])) return i;
    return -1;
}

static blk_dev *boot_disk(void)
{
    for (int i = 0; i < blk_count(); i++) {
        blk_dev *b = blk_get(i);
        if ((b->flags & BLK_BOOT) && !b->parent) return b;
    }
    return 0;
}

/* the drive this system started from, if it can take a request: 0, *out
 * and its MBR disk signature; else -errno and why */
static int usable(blk_dev **out, uint32_t *sig, char *why, size_t wcap)
{
    blk_dev *d = boot_disk();
    if (!blk_booted_from_disk() || !d || d->bus == BLK_BUS_RAM) {
        ksnprintf(why, wcap, "this system did not start from an installed drive (a network or MEMDISK "
                  "boot); only the drive's own system can ask for it");
        return -ENODEV;
    }
    if (d->sector_size != 512 || d->sectors <= NETONCE_PART_MIN) {
        ksnprintf(why, wcap, "/dev/%s is too small for a layout-2 boot area", d->name);
        return -ENOSPC;
    }
    uint8_t *s = kmalloc(512);
    if (!s) return -ENOMEM;
    int rc = blk_read(d, 0, 1, s);
    if (rc) {
        ksnprintf(why, wcap, "reading the MBR of /dev/%s: %s", d->name, kstrerror(rc));
        goto out;
    }
    if (get_le16(s + 510) != 0xAA55 || !s[446 + 4]) {
        ksnprintf(why, wcap, "/dev/%s has no partition table", d->name);
        rc = -EINVAL;
        goto out;
    }
    for (int i = 0; i < 4; i++) {
        const uint8_t *e = s + 446 + 16 * i;
        if (e[4] && get_le32(e + 8) < NETONCE_PART_MIN) {
            ksnprintf(why, wcap, "/dev/%s has no layout-2 boot area (partition %d starts at LBA %u, not "
                      "65536 or later); a first install gives it one", d->name, i + 1, get_le32(e + 8));
            rc = -EOPNOTSUPP;
            goto out;
        }
    }
    *sig = get_le32(s + 440);
    if ((rc = blk_read(d, 16, 1, s))) {
        ksnprintf(why, wcap, "reading stage 2 on /dev/%s: %s", d->name, kstrerror(rc));
        goto out;
    }
    if (memcmp(s + 496, "NETONCE1", 8) || memcmp(s + 504, "KMAX", 4)) {
        ksnprintf(why, wcap, "the stage 2 on /dev/%s is older than network boot once; update its boot "
                  "code first", d->name);
        rc = -EOPNOTSUPP;
        goto out;
    }
    *out = d;
out:
    kmfree(s);
    return rc;
}

int netonce_check(char *why, size_t wcap)
{
    blk_dev *d;
    uint32_t sig;
    return usable(&d, &sig, why, wcap);
}

/* the sum of the 8 dwords of the netonce block (+0..+31) */
static uint32_t nb_sum(const uint8_t *s)
{
    uint32_t sum = 0;
    for (int i = 0; i < NETONCE_BLOCK; i += 4) sum += get_le32(s + i);
    return sum;
}

/* a valid request for this drive in s: 1 (and *via), else 0 */
static int valid(const uint8_t *s, uint32_t sig, int *via)
{
    if (memcmp(s, "DVBOOTCT", 8) || get_le32(s + 8) != NETONCE_VERSION ||
        get_le32(s + 12) != NETONCE_REQ_NET1 || get_le32(s + 16) != sig || nb_sum(s))
        return 0;
    if (via) *via = get_le32(s + 20) <= NETONCE_VIA_INT18 ? (int)get_le32(s + 20) : NETONCE_VIA_AUTO;
    return 1;
}

/* write s to the boot-control sector and read it back */
static int put_sector(blk_dev *d, const uint8_t *s)
{
    uint8_t *v = kmalloc(512);
    if (!v) return -ENOMEM;
    int rc = blk_allow_write(d, "root");
    if (!rc) rc = blk_write(d, NETONCE_LBA, 1, s);
    if (!rc) rc = blk_flush(d);
    if (!rc) rc = blk_read(d, NETONCE_LBA, 1, v);
    if (!rc && memcmp(s, v, 512)) rc = -EIO;
    kmfree(v);
    return rc;
}

int netonce_set(int via, char *why, size_t wcap)
{
    blk_dev *d;
    uint32_t sig;
    int rc;
    if (via < NETONCE_VIA_AUTO || via > NETONCE_VIA_INT18) {
        ksnprintf(why, wcap, "unknown way to start from the network (auto, rom or int18)");
        return -EINVAL;
    }
    if ((rc = usable(&d, &sig, why, wcap))) {
        klog(KLOG_WARN, "netonce: refused: %s", why);
        return rc;
    }
    uint8_t *s = kmalloc(512);
    if (!s) return -ENOMEM;
    rc = blk_read(d, NETONCE_LBA, 1, s);
    if (!rc) {                      /* only the netonce block: +32..511 (the slots block) stay */
        memset(s, 0, NETONCE_BLOCK);
        memcpy(s, "DVBOOTCT", 8);
        put_le32(s + 8, NETONCE_VERSION);
        put_le32(s + 12, NETONCE_REQ_NET1);
        put_le32(s + 16, sig);
        put_le32(s + 20, (uint32_t)via);
        put_le32(s + 24, (uint32_t)clock_time());
        put_le32(s + 28, 0u - nb_sum(s));
        rc = put_sector(d, s);
    }
    kmfree(s);
    if (rc) {
        ksnprintf(why, wcap, "writing LBA %u of /dev/%s: %s", NETONCE_LBA, d->name, kstrerror(rc));
        klog(KLOG_WARN, "netonce: refused: %s", why);
        return rc;
    }
    klog(KLOG_NOTICE, "netonce: network boot once set on /dev/%s (LBA %u, via %s)", d->name, NETONCE_LBA,
         via_names[via]);
    return 0;
}

int netonce_pending(int *via)
{
    blk_dev *d;
    uint32_t sig;
    char why[160];
    int rc = usable(&d, &sig, why, sizeof why);
    if (rc) return rc;
    uint8_t *s = kmalloc(512);
    if (!s) return -ENOMEM;
    rc = blk_read(d, NETONCE_LBA, 1, s);
    if (!rc) rc = valid(s, sig, via);
    kmfree(s);
    return rc;
}

int netonce_cancel(char *why, size_t wcap)
{
    blk_dev *d;
    uint32_t sig;
    int rc = usable(&d, &sig, why, wcap);
    if (rc) return rc;
    uint8_t *s = kmalloc(512);
    if (!s) return -ENOMEM;
    rc = blk_read(d, NETONCE_LBA, 1, s);
    if (!rc && valid(s, sig, 0)) {  /* zeros over the netonce block only; +32..511 stay */
        memset(s, 0, NETONCE_BLOCK);
        rc = put_sector(d, s);
    }
    kmfree(s);
    if (rc) ksnprintf(why, wcap, "writing LBA %u of /dev/%s: %s", NETONCE_LBA, d->name, kstrerror(rc));
    else klog(KLOG_NOTICE, "netonce: network boot once cancelled on /dev/%s", d->name);
    return rc;
}

/* as update.c's upd_restart: save, send the PC the rest of the log, then
 * restart through power_request(1), which plays the shutdown sound like
 * every other restart */
static void restart_now(void)
{
    vfs_sync();
    net_flush();
    power_request(1);
}

int netonce_reboot(int via, char *why, size_t wcap)
{
    int rc = netonce_set(via, why, wcap);
    if (rc) return rc;
    klog(KLOG_NOTICE, "netonce: restarting; the next start is from the network, once");
    restart_now();
    return 0;
}

static void reboot_task(void *arg)
{
    char why[200];
    netonce_reboot((int)(uintptr_t)arg, why, sizeof why);  /* a refusal is logged ("netonce: refused") */
}

void netonce_reboot_async(int via)
{
    if (mod_task_spawn(net_self, "netonce", reboot_task, (void *)(uintptr_t)via, 0) < 0)
        klog(KLOG_WARN, "netonce: refused: no task for it");
}

/* ------------------------------------------------------------- /proc/netonce
 * the commands (reboot --network, netboot-once) are ring-3
 * programs now (/usr/bin/reboot, /usr/bin/netboot-once, package hw-tools);
 * this file is their way in.  The sector, the reboot and the remote
 * console's reboot-net stay here: the PC's reinstall path needs them with no
 * ring 3 at all.
 *   read:  "state unavailable\nwhy <reason>\n" | "state available\n" |
 *          "state armed\nvia <auto|rom|int18>\n", then "last <reason>\n"
 *          when the last write was refused
 *   write: "arm [VIA]", "cancel", "reboot [VIA]" (arm, then restart); a
 *          refusal returns -errno and leaves its reason in "last" */
static char last_why[200];

static ssize_t pn_read(void *ctx, void *buf, size_t n, uint64_t off, int fl)
{
    (void)ctx; (void)fl;
    char b[512], why[200];
    int len, pv = 0;
    if (netonce_check(why, sizeof why)) len = ksnprintf(b, sizeof b, "state unavailable\nwhy %s\n", why);
    else {
        int rc = netonce_pending(&pv);
        if (rc < 0) len = ksnprintf(b, sizeof b, "state unavailable\nwhy reading the boot-control sector: %s\n", kstrerror(rc));
        else if (rc) len = ksnprintf(b, sizeof b, "state armed\nvia %s\n", via_names[pv]);
        else len = ksnprintf(b, sizeof b, "state available\n");
    }
    if (last_why[0] && len < (int)sizeof b) len += ksnprintf(b + len, sizeof b - (size_t)len, "last %s\n", last_why);
    if (len > (int)sizeof b - 1) len = (int)sizeof b - 1;
    if (off >= (uint64_t)len) return 0;
    if (n > (size_t)len - off) n = (size_t)len - (size_t)off;
    memcpy(buf, b + off, n);
    return (ssize_t)n;
}

static ssize_t pn_write(void *ctx, const void *buf, size_t n, uint64_t off, int fl)
{
    (void)ctx; (void)off; (void)fl;
    char c[48];
    size_t k = n < sizeof c - 1 ? n : sizeof c - 1;
    memcpy(c, buf, k);
    c[k] = 0;
    while (k && (c[k - 1] == '\n' || c[k - 1] == ' ')) c[--k] = 0;
    char *arg = strchr(c, ' ');
    if (arg) *arg++ = 0;
    int via = arg && *arg ? netonce_via_parse(arg) : NETONCE_VIA_AUTO, rc;
    last_why[0] = 0;
    if (via < 0) { strlcpy(last_why, "unknown way to start from the network (auto, rom or int18)", sizeof last_why); return -EINVAL; }
    if (!strcmp(c, "arm")) rc = netonce_set(via, last_why, sizeof last_why);
    else if (!strcmp(c, "cancel")) rc = netonce_cancel(last_why, sizeof last_why);
    else if (!strcmp(c, "reboot")) rc = netonce_reboot(via, last_why, sizeof last_why);
    else return -EINVAL;
    if (!rc) last_why[0] = 0;
    return rc ? rc : (ssize_t)n;
}

static const struct vfs_node_ops pn_ops = { 0, pn_read, pn_write, 0, 0, 0, 0 };

/* net_mod.c, at every start of the add-on; how: mod_live_reason (0: fresh data) */
void netonce_init(struct module *self, int how)
{
    if (!how) vfs_synth_remove("/proc/netonce");
    vfs_synth_node_mod("/proc/netonce", S_IFREG | 0600, 0, &pn_ops, 0, self);
    if (how) return;
    const volatile struct bootinfo *bi = (const volatile struct bootinfo *)(uintptr_t)BOOTINFO_ADDR;
    if (bi->magic == BOOTINFO_MAGIC && (bi->flags & BI_NETONCE) && (bi->flags & BI_DISKBOOT)) {
        uint32_t st = bi->netonce;
        klog(KLOG_WARN, "netonce: network boot did not happen: %s; started from the drive",
             st == NETONCE_ST_ROM_RET ? "the network card's boot ROM gave the start back (no boot file, or "
                                        "LOCALBOOT)" :
             st == NETONCE_ST_I18_RET ? "the BIOS returned from int 18h" :
             st == NETONCE_ST_NOROM ? "no network boot ROM was found" :
             st == NETONCE_ST_NOCLEAR ? "the request could not be cleared" : "an unknown reason");
    }
}
