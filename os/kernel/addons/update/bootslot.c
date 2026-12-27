/* bootslot.c -- the two kernel slots of an installed DeviOS drive (bootslot.h,
 * modular contract 5.7, docs/core-slots.md).
 *
 * The OS side, part of the add-on update.ko (update_mod.c
 * includes this file): which slot this start came from (stage 2 says so in the
 * boot-info block), writing a new core to the slot that is not active and
 * arming it for one try, the confirmation 60 s after "wm: desktop up", and
 * /proc/bootslot for the `bootslot` command (user/sys/slots.c).  A core whose
 * update.ko does not load is never confirmed: the start after it is the
 * confirmed core's again.
 *
 * Writes go through the block layer's write gate as "root": open only on the
 * drive this installed system booted from (blk.h, case 2).  The boot-control
 * sector (LBA 65535) is shared with network boot once (netonce.c): every
 * write here reads the sector and changes only +32..+127, then reads the
 * whole sector back.  A network or MEMDISK start, an older drive (partition 1
 * inside the boot area) and a drive whose stage 2 has no "DVSLOTS1" are
 * refused with a reason; nothing is written.
 *
 * on a drive shared with other systems all this is in our boot partition (bootarea.h, bootdev.h): boot_dev
 * gives that partition as the device, and every sector number counts from its start. */
#include <stdint.h>
#include "bootslot.h"
#include "handover.h"   /* handover_active */
#include "blk.h"
#include "bootinfo.h"
#include "bootdev.h"
#include "bootextra.h"
#include "klib.h"
#include "debug.h"
#include "task.h"
#include "vfs.h"
#include "modset.h"
#include "kdisp.h"      /* kdisp_in_recovery */
#include "recovery.h"
#include "crashrec.h"
#include "trywd.h"
#include "devupd.h"
#include "ptext.h"
#include "imgmap.h"     /* image-root: IMGMAP_MODEL, KNOWS_IMG */

int blk_booted_from_disk(void);                 /* blk.c (disk_int.h) */

#define KADDR       0x100000u                   /* the kernel's load address (= KERNEL_ADDR in anim.asm) */
#define OLD_SECTORS 2031u                       /* a kernel without the DVKL header: LBA 17-2047 */
#define CHUNK       256u                        /* sectors per write/check: 128 KiB */

static int      run_slot = -1;                  /* bootslot_running */
static uint32_t run_how;                        /* BOOTSLOT_BOOT_* */
static int      boot_valid;                     /* the slots block was valid at this start ... */
static uint32_t boot_gen;                       /* ... with this generation (after stage 2's write) */
static int      busy;                           /* one slots operation at a time */

static const char *const st_names[4] = { "none", "armed", "trying", "failed" };
static int      confirmed_now;                  /* confirm() just confirmed this start's try */
static char     tried_build[17];                /* the try's build id as the updater wrote it */
static int      own_click;                      /* DVU_OWN_CONFIRM: the owner said Keep */

/* the owner's own core, "own-N" (apps/keeper/own.h): only their click confirms it, no time and no clean restart */
static int own_try_runs(void) { return run_how == BOOTSLOT_BOOT_TRY && !strncmp(tried_build, "own-", 4); }

void power_reboot(void);                        /* net.h: 8042 pulse, 0xCF9, a triple fault */

/* the fw_cfg command line (QEMU only, never /etc/devios/cmdline) holds key=1 */
static int fwcfg_on(const char *key)
{
    char cl[512];
    long n = kfwcfg_read("opt/devios/cmdline", cl, sizeof cl - 1);
    size_t l = strlen(key);
    if (n <= 0) return 0;
    cl[n] = 0;
    for (char *p = cl; (p = strstr(p, key)); p++)
        if ((p == cl || p[-1] == ' ') && p[l] == '=' && p[l + 1] == '1' && (!p[l + 2] || p[l + 2] == ' ' || p[l + 2] == '\n'))
            return 1;
    return 0;
}

static const char *st_name(uint32_t st) { return st < 4 ? st_names[st] : "unknown"; }
static char slot_ch(uint32_t s) { return s ? 'B' : 'A'; }
static uint32_t slot_lba(uint32_t s) { return s ? BOOTSLOT_LBA_B : BOOTSLOT_LBA_A; }

int bootslot_running(void)
{
    return run_slot;
}

/* the device with the boot area: the drive we started from, or our boot partition on a shared one; 0 and why */
static blk_dev *boot_dev(char *why, size_t cap)
{
    if (area_info()) return boot_part(why, cap);
    for (int i = 0; i < blk_count(); i++) {
        blk_dev *b = blk_get(i);
        if ((b->flags & BLK_BOOT) && !b->parent) return b;
    }
    ksnprintf(why, cap, "this system was not started from an installed disk");
    return 0;
}

/* the drive this system started from, if its slots can be used: 0, *out and
 * its MBR disk signature; else -errno and why */
static int usable(blk_dev **out, uint32_t *sig, char *why, size_t cap)
{
    blk_dev *d = boot_dev(why, cap);
    if (!d && area_info()) return -ENODEV;
    if (!blk_booted_from_disk() || !d || d->bus == BLK_BUS_RAM) {
        ksnprintf(why, cap, "this system did not start from an installed drive (a network or MEMDISK start)");
        return -ENODEV;
    }
    if (d->sector_size != 512 || d->sectors <= BOOTSLOT_PART_MIN) {
        ksnprintf(why, cap, "/dev/%s is too small for a layout-2 boot area", d->name);
        return -ENOSPC;
    }
    uint8_t *s = kmalloc(512);
    if (!s) return -ENOMEM;
    int rc = blk_read(d, 0, 1, s);
    if (rc) {
        ksnprintf(why, cap, "reading the MBR of /dev/%s: %s", d->name, kstrerror(rc));
        goto out;
    }
    if (!d->parent && (get_le16(s + 510) != 0xAA55 || !s[446 + 4])) {
        ksnprintf(why, cap, "/dev/%s has no partition table", d->name);
        rc = -EINVAL;
        goto out;
    }
    for (int i = 0; i < 4 && !d->parent; i++) {        /* our boot partition: boot_part has looked at it */
        const uint8_t *e = s + 446 + 16 * i;
        if (e[4] && get_le32(e + 8) < BOOTSLOT_PART_MIN) {
            ksnprintf(why, cap, "/dev/%s has no layout-2 boot area (partition %d starts at LBA %u)", d->name,
                      i + 1, get_le32(e + 8));
            rc = -EOPNOTSUPP;
            goto out;
        }
    }
    *sig = get_le32(s + 440);
    if ((rc = blk_read(d, 16, 1, s))) {
        ksnprintf(why, cap, "reading stage 2 on /dev/%s: %s", d->name, kstrerror(rc));
        goto out;
    }
    if (memcmp(s + 488, "DVSLOTS1", 8) || memcmp(s + 504, "KMAX", 4)) {
        ksnprintf(why, cap, "the stage 2 on /dev/%s is older than the kernel slots; update its boot code first",
                  d->name);
        rc = -EOPNOTSUPP;
        goto out;
    }
    *out = d;
out:
    kmfree(s);
    return rc;
}

/* the sum of the 24 dwords of the slots block (+32..+127) */
static uint32_t sl_sum(const uint8_t *s)
{
    uint32_t sum = 0;
    for (int i = 0; i < BOOTSLOT_BLOCK_LEN; i += 4) sum += get_le32(s + BOOTSLOT_BLOCK_OFF + i);
    return sum;
}

/* a valid slots block for this drive in sector s: 1 (and *b), else 0 */
static int parse(const uint8_t *s, uint32_t sig, struct bootslot_block *b)
{
    if (memcmp(s + 32, "DVSLOTS1", 8) || get_le32(s + 40) != sig || sl_sum(s) || get_le32(s + 44) > 1)
        return 0;
    b->active = get_le32(s + 44);
    b->try_slot = get_le32(s + 48);
    b->state = get_le32(s + 52);
    b->sectors[0] = get_le32(s + 56);
    b->sectors[1] = get_le32(s + 60);
    b->generation = get_le32(s + 96);
    for (int i = 0; i < 2; i++) {
        memcpy(b->build[i], s + 64 + 16 * i, 16);
        b->build[i][16] = 0;
    }
    return 1;
}

/* b into +32..+127 of sector s (the rest of s stays as it is) */
static void encode(uint8_t *s, uint32_t sig, const struct bootslot_block *b)
{
    memset(s + BOOTSLOT_BLOCK_OFF, 0, BOOTSLOT_BLOCK_LEN);
    memcpy(s + 32, "DVSLOTS1", 8);
    put_le32(s + 40, sig);
    put_le32(s + 44, b->active);
    put_le32(s + 48, b->try_slot);
    put_le32(s + 52, b->state);
    put_le32(s + 56, b->sectors[0]);
    put_le32(s + 60, b->sectors[1]);
    for (int i = 0; i < 2; i++) memcpy(s + 64 + 16 * i, b->build[i], strnlen(b->build[i], 16));
    put_le32(s + 96, b->generation);
    put_le32(s + 124, 0u - sl_sum(s));
}

/* the sectors stage 2 loads for an image whose first bytes are h: from the
 * layout-2 header, OLD_SECTORS without one; 0 for a header it refuses */
static uint32_t image_sectors(const uint8_t *h)
{
    if (memcmp(h + 4, "DVKL", 4)) return OLD_SECTORS;
    uint32_t end = get_le32(h + 8);
    if (end <= KADDR || end - KADDR > BOOTSLOT_MAX_SECTORS * 512u) return 0;
    return (end - KADDR + 511) / 512;
}

/* the bytes of a kernel.bin with the layout-2 header (checked before) */
static uint32_t image_bytes(const uint8_t *im) { return get_le32(im + 8) - KADDR; }

/* the block a drive without one stands for: slot A (LBA 17) active, alone */
static int default_block(blk_dev *d, uint8_t *s, struct bootslot_block *b)
{
    memset(b, 0, sizeof *b);
    b->try_slot = BOOTSLOT_NONE;
    int rc = blk_read(d, BOOTSLOT_LBA_A, 1, s);
    if (rc) return rc;
    b->sectors[0] = image_sectors(s);
    if (run_slot == 0) strlcpy(b->build[0], debug_build_id(), sizeof b->build[0]);
    return 0;
}

/* s (the whole boot-control sector) to the drive, flushed and read back;
 * gate: open the write gate as "root" first (else the caller has opened it) */
static int put_sector_g(blk_dev *d, const uint8_t *s, int gate)
{
    uint8_t *v = kmalloc(512);
    if (!v) return -ENOMEM;
    int rc = gate ? blk_allow_write(d, "root") : 0;
    if (!rc) rc = blk_write(d, BOOTSLOT_CTL_LBA, 1, s);
    if (!rc) rc = blk_flush(d);
    if (!rc) rc = blk_read(d, BOOTSLOT_CTL_LBA, 1, v);
    if (!rc && memcmp(s, v, 512)) rc = -EIO;
    kmfree(v);
    return rc;
}

static int put_sector(blk_dev *d, const uint8_t *s)
{
    return put_sector_g(d, s, 1);
}

static int lock(void)
{
    while (busy) {
        if (task_in_main()) return -EBUSY;
        task_sleep_ms(10);
    }
    busy = 1;
    return 0;
}

static void unlock(void)
{
    busy = 0;
}

/* the drive's block into *b: 1 valid, 0 none (*b = the default), or -errno;
 * s: a 512-byte buffer that ends up holding the sector */
static int read_block(blk_dev *d, uint32_t sig, uint8_t *s, struct bootslot_block *b)
{
    int rc = blk_read(d, BOOTSLOT_CTL_LBA, 1, s);
    if (rc) return rc;
    if (parse(s, sig, b)) return 1;
    uint8_t *h = kmalloc(512);
    if (!h) return -ENOMEM;
    rc = default_block(d, h, b);
    kmfree(h);
    return rc ? rc : 0;
}

int bootslot_read(struct bootslot_block *b, char *why, size_t cap)
{
    blk_dev *d;
    uint32_t sig;
    int rc = usable(&d, &sig, why, cap);
    if (rc) return rc;
    uint8_t *s = kmalloc(512);
    if (!s) return -ENOMEM;
    rc = read_block(d, sig, s, b);
    kmfree(s);
    if (rc < 0) ksnprintf(why, cap, "reading LBA %u of /dev/%s: %s", BOOTSLOT_CTL_LBA, d->name, kstrerror(rc));
    return rc;
}

/* len bytes of im to LBA lba.., zero-padded to whole sectors, flushed, then
 * read back and compared */
static int write_image(blk_dev *d, uint32_t lba, const uint8_t *im, size_t len)
{
    uint32_t ns = (uint32_t)((len + 511) / 512), n;
    uint8_t *tmp = kmalloc(CHUNK * 512), *v = kmalloc(CHUNK * 512);
    int rc = tmp && v ? 0 : -ENOMEM;
    for (int pass = 0; pass < 2 && !rc; pass++) {       /* 0: write, 1: check */
        for (uint32_t o = 0; !rc && o < ns; o += n) {
            n = ns - o < CHUNK ? ns - o : CHUNK;
            size_t off = (size_t)o * 512, bytes = (size_t)n * 512;
            const uint8_t *src = im + off;
            if (off + bytes > len) {                    /* the last, partial sector */
                memset(tmp, 0, bytes);
                memcpy(tmp, im + off, len - off);
                src = tmp;
            }
            if (!pass) rc = blk_write(d, lba + o, n, src);
            else if (!(rc = blk_read(d, lba + o, n, v)) && memcmp(src, v, bytes)) rc = -EIO;
        }
        if (!pass && !rc) rc = blk_flush(d);
    }
    kmfree(tmp);
    kmfree(v);
    return rc;
}

static uint32_t fnv32(const uint8_t *p, size_t n)
{
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++) {
        h ^= p[i];
        h *= 16777619u;
        if (!(i & 0xFFFFF)) task_yield();
    }
    return h;
}

/* ---- nvme.ko beside the kernel (bootextra.h): on an NVMe drive only */
int bootslot_wants_extra(blk_dev *d) { return d && (d->parent ? d->parent : d)->bus == BLK_BUS_NVME; }

/* A release from before the start from an NVMe drive has the same KABI, but its nvme.ko opens no drive for writing and its core finds no root there: it must
 * not get into a slot of such a drive (an old release on a feed, going back to one).  What tells them apart is a message that each of the two has had since
 * then (bootextra.h). */
static int holds(const uint8_t *p, size_t n, const char *s)
{
    size_t l = strlen(s);
    for (size_t i = 0; i + l <= n; i++) if (p[i] == (uint8_t)s[0] && !memcmp(p + i, s, l)) return 1;
    return 0;
}

static const char *extra_bad(const uint8_t *im, size_t len, const uint8_t *ko, size_t n)
{
    char abi[17];
    size_t i = 0;
    if (!ko || n < 4096 || n > BOOTX_MAX || memcmp(ko, "\177ELF", 4)) return "it is not an add-on, or too big";
    if (!bootx_kabi(im, len, abi)) return "the kernel does not say which add-ons are its own";
    while (i + 16 <= n && memcmp(ko + i, abi, 16)) i++;
    if (i + 16 > n) return "it was built for another kernel";
    if (len + n + 8192 > BOOTX_AT * 512u) return "the kernel is too big to have it beside it";
    if (!holds(ko, n, KNOWS_KO) || !holds(im, len, KNOWS_IM)) return "this release is from before DeviOS could start from an NVMe drive";
    return 0;
}

/* image-root (kernel/imgmap.h): DeviOS's drive is an image file, and an nvme.ko from before that would not know it */
static const char *extra_img_bad(blk_dev *d, const uint8_t *ko, size_t n)
{
    blk_dev *w = d && d->parent ? d->parent : d;
    if (!w || strcmp(w->model, IMGMAP_MODEL) || holds(ko, n, KNOWS_IMG)) return 0;
    return "this release is from before DeviOS could start from an image file";
}

int bootslot_put_extra(blk_dev *d, int slot, const uint8_t *im, size_t len, const uint8_t *ko, size_t n, char *why, size_t cap)
{
    const char *bad = extra_bad(im, len, ko, n);
    if (!bad) bad = extra_img_bad(d, ko, n);
    if (bad) { ksnprintf(why, cap, "nvme.ko for the kernel's slot: %s", bad); return -EINVAL; }
    struct bootx *x = kzalloc(sizeof *x);
    int rc = x ? 0 : -ENOMEM;
    if (!rc) {
        memcpy(x->magic, BOOTX_MAGIC, 8);
        strlcpy(x->name, "nvme", sizeof x->name);
        x->len = (uint32_t)n;
        x->crc = bootx_crc(0, ko, n);
        x->kernel_len = image_bytes(im);
        x->kernel_crc = bootx_crc(0, im, x->kernel_len);
        x->check = 0u - bootx_sum(x);
        rc = write_image(d, slot_lba((uint32_t)slot) + BOOTX_AT + 1, ko, n);
        if (!rc) rc = write_image(d, slot_lba((uint32_t)slot) + BOOTX_AT, (const uint8_t *)x, sizeof *x);
    }
    kmfree(x);
    if (rc) ksnprintf(why, cap, "writing nvme.ko beside the kernel in slot %c: %s", slot_ch((uint32_t)slot), kstrerror(rc));
    else klog(KLOG_NOTICE, "bootslot: nvme.ko (%u KB) is beside the kernel in slot %c", (unsigned)(n / 1024), slot_ch((uint32_t)slot));
    return rc;
}

/* the installed nvme.ko that belongs to the kernel im */
static int extra_read(const uint8_t *im, size_t len, void **ko, size_t *n, char *why, size_t cap)
{
    char abi[17], p[64];
    int rc = -EINVAL;
    *ko = 0;
    if (bootx_kabi(im, len, abi)) {
        ksnprintf(p, sizeof p, "/lib/modules/%s/nvme.ko", abi);
        rc = vfs_read_all(p, ko, n, BOOTX_MAX);
    }
    const char *bad = rc ? "it cannot be read" : extra_bad(im, len, *ko, *n);
    if (!bad) return 0;
    ksnprintf(why, cap, "this drive starts with nvme.ko beside the kernel, and the new one is not usable: %s", bad);
    kmfree(*ko);
    *ko = 0;
    return rc ? rc : -EINVAL;
}

int bootslot_write_core_id(const void *image, size_t len, const char *build, char *why, size_t cap)
{
    const uint8_t *im = (const uint8_t *)image;
    blk_dev *d = 0;
    uint32_t sig, hs, ns = (uint32_t)((len + 511) / 512), target = 1;
    struct bootslot_block b;
    char id[17];
    uint8_t *s = 0;
    void *ko = 0;
    size_t kn = 0;
    int rc;
    if (!im || len < 16 || memcmp(im + 4, "DVKL", 4)) {
        ksnprintf(why, cap, "not a kernel image with the layout-2 header (\"DVKL\" at byte 4)");
        rc = -EINVAL;
        goto refused;
    }
    hs = image_sectors(im);
    if (len > BOOTSLOT_MAX_SECTORS * 512u || !hs || hs > ns) {
        ksnprintf(why, cap, "the image (%lu bytes, its header says %u sectors) does not fit a slot of %u sectors",
                  (unsigned long)len, hs, BOOTSLOT_MAX_SECTORS);
        rc = -EFBIG;
        goto refused;
    }
    if (build && build[0]) strlcpy(id, build, sizeof id);
    else ksnprintf(id, sizeof id, "fnv-%08x", fnv32(im, len));
    if ((rc = lock())) {
        ksnprintf(why, cap, "another slots operation is running");
        goto refused;
    }
    if ((rc = usable(&d, &sig, why, cap))) goto out;
    if (bootslot_wants_extra(d) && (rc = extra_read(im, len, &ko, &kn, why, cap))) goto out;       /* before anything is written */
    if (ko && extra_img_bad(d, ko, kn)) {
        ksnprintf(why, cap, "nvme.ko for the kernel's slot: %s", extra_img_bad(d, ko, kn));
        rc = -EINVAL;
        goto out;
    }
    if (!(s = kmalloc(512))) { rc = -ENOMEM; goto io; }
    if ((rc = read_block(d, sig, s, &b)) < 0) goto io;
    target = 1 - b.active;
    /* 1. the target slot empty in the block, so no start loads it half-written */
    b.sectors[target] = 0;
    memset(b.build[target], 0, sizeof b.build[target]);
    if (b.try_slot == target) {
        b.try_slot = BOOTSLOT_NONE;
        b.state = BOOTSLOT_ST_NONE;
    }
    b.generation++;
    encode(s, sig, &b);
    if ((rc = put_sector(d, s))) goto io;
    /* 2. the image, read back */
    if ((rc = write_image(d, slot_lba(target), im, len))) goto io;
    if (ko && (rc = bootslot_put_extra(d, (int)target, im, len, ko, kn, why, cap))) goto out;
    /* 3. armed (the sector again: netonce may have written its block meanwhile) */
    if ((rc = blk_read(d, BOOTSLOT_CTL_LBA, 1, s))) goto io;
    if (!parse(s, sig, &b)) { rc = -EIO; goto io; }
    b.sectors[target] = ns;
    memset(b.build[target], 0, sizeof b.build[target]);
    strlcpy(b.build[target], id, sizeof b.build[target]);
    b.try_slot = target;
    b.state = BOOTSLOT_ST_ARMED;
    b.generation++;
    encode(s, sig, &b);
    rc = put_sector(d, s);
io:
    if (rc) ksnprintf(why, cap, "writing slot %c of /dev/%s: %s", slot_ch(target), d->name, kstrerror(rc));
out:
    kmfree(s);
    kmfree(ko);
    unlock();
    if (!rc) {
        klog(KLOG_NOTICE, "bootslot: wrote slot %c (LBA %u, %u sectors, build %s); armed: the next start tries it "
             "once, slot %c stays the confirmed one", slot_ch(target), slot_lba(target), ns, id,
             slot_ch(1 - target));
        return 0;
    }
refused:
    klog(KLOG_WARN, "bootslot: refused: %s", why);
    return rc;
}

int bootslot_usable(char *why, size_t cap)
{
    blk_dev *d;
    uint32_t sig;
    return usable(&d, &sig, why, cap);
}

int bootslot_check_armed(const void *image, size_t len, char *why, size_t cap)
{
    blk_dev *d;
    uint32_t sig, ns = (uint32_t)((len + 511) / 512);
    struct bootslot_block b;
    uint8_t *s = 0;
    int rc = usable(&d, &sig, why, cap);
    if (rc) return rc;
    if ((rc = lock())) { ksnprintf(why, cap, "another slots operation is running"); return rc; }
    if (!(s = kmalloc(512))) { rc = -ENOMEM; goto out; }
    if ((rc = read_block(d, sig, s, &b)) < 0) {
        ksnprintf(why, cap, "reading LBA %u of /dev/%s: %s", BOOTSLOT_CTL_LBA, d->name, kstrerror(rc));
        goto out;
    }
    if (rc != 1 || b.state != BOOTSLOT_ST_ARMED || b.try_slot > 1 || b.sectors[b.try_slot] != ns) {
        ksnprintf(why, cap, "the slots block no longer arms this core (state %s)", st_name(b.state));
        rc = -ECANCELED;
        goto out;
    }
    uint8_t *v = kmalloc(CHUNK * 512), *t = kmalloc(CHUNK * 512);
    rc = v && t ? 0 : -ENOMEM;
    for (uint32_t o = 0, n; !rc && o < ns; o += n) {
        n = ns - o < CHUNK ? ns - o : CHUNK;
        size_t off = (size_t)o * 512, bytes = (size_t)n * 512;
        memset(t, 0, bytes);
        memcpy(t, (const uint8_t *)image + off, off + bytes > len ? len - off : bytes);
        if ((rc = blk_read(d, slot_lba(b.try_slot) + o, n, v))) break;
        if (memcmp(t, v, bytes)) {
            ksnprintf(why, cap, "slot %c differs from the new core at sector %u", slot_ch(b.try_slot), o);
            rc = -EIO;
        }
    }
    if (rc && rc != -EIO) ksnprintf(why, cap, "reading slot %c: %s", slot_ch(b.try_slot), kstrerror(rc));
    if (!rc && bootslot_wants_extra(d)) {               /* and nvme.ko beside it is this kernel's */
        const struct bootx *x = (const struct bootx *)v;
        if ((rc = blk_read(d, slot_lba(b.try_slot) + BOOTX_AT, 1, v)) || memcmp(x->magic, BOOTX_MAGIC, 8) || bootx_sum(x) ||
            x->kernel_len != image_bytes(image) || x->kernel_crc != bootx_crc(0, image, x->kernel_len)) {
            ksnprintf(why, cap, "slot %c has no nvme.ko for the new core", slot_ch(b.try_slot));
            rc = -EIO;
        }
    }
    kmfree(v);
    kmfree(t);
out:
    kmfree(s);
    unlock();
    return rc < 0 ? rc : 0;
}

/* the armed try is taken back.  keep: the kernel stays in its slot, as the one before this one does after an update */
static int take_back(int keep, char *why, size_t cap)
{
    blk_dev *d;
    uint32_t sig;
    struct bootslot_block b;
    uint8_t *s = 0;
    int rc = usable(&d, &sig, why, cap);
    if (rc) return rc;
    if ((rc = lock())) { ksnprintf(why, cap, "another slots operation is running"); return rc; }
    if (!(s = kmalloc(512))) { rc = -ENOMEM; goto out; }
    if ((rc = read_block(d, sig, s, &b)) < 0) {
        ksnprintf(why, cap, "reading LBA %u of /dev/%s: %s", BOOTSLOT_CTL_LBA, d->name, kstrerror(rc));
        goto out;
    }
    if (rc == 1 && b.state == BOOTSLOT_ST_ARMED && b.try_slot <= 1) {
        uint32_t t = b.try_slot;
        if (!keep) {
            b.sectors[t] = 0;
            memset(b.build[t], 0, sizeof b.build[t]);
        }
        b.try_slot = BOOTSLOT_NONE;
        b.state = BOOTSLOT_ST_NONE;
        b.generation++;
        encode(s, sig, &b);
        if ((rc = put_sector(d, s))) {
            ksnprintf(why, cap, "writing LBA %u of /dev/%s: %s", BOOTSLOT_CTL_LBA, d->name, kstrerror(rc));
            goto out;
        }
        klog(KLOG_NOTICE, "bootslot: the try of slot %c is taken back%s: the next start loads slot %c", slot_ch(t),
             keep ? ", its kernel stays there" : "", slot_ch(b.active));
    }
    rc = 0;
out:
    kmfree(s);
    unlock();
    return rc;
}

int bootslot_disarm(char *why, size_t cap) { return take_back(0, why, cap); }

int bootslot_write_core(const void *image, size_t len, char *why, size_t cap)
{
    return bootslot_write_core_id(image, len, 0, why, cap);
}

int bootslot_slot_a_written(struct blk_dev *d, uint32_t sectors)
{
    struct bootslot_block b;
    uint8_t *s = kmalloc(512);
    if (!s) return -ENOMEM;
    int rc = blk_read(d, 0, 1, s);
    uint32_t sig = get_le32(s + 440);
    if (!rc) rc = blk_read(d, BOOTSLOT_CTL_LBA, 1, s);
    if (!rc && parse(s, sig, &b) &&
        (b.active || b.try_slot != BOOTSLOT_NONE || b.state != BOOTSLOT_ST_NONE || b.sectors[0] != sectors)) {
        b.active = 0;
        b.try_slot = BOOTSLOT_NONE;
        b.state = BOOTSLOT_ST_NONE;
        b.sectors[0] = sectors;
        memset(b.build[0], 0, sizeof b.build[0]);
        b.generation++;
        encode(s, sig, &b);
        rc = put_sector_g(d, s, 0);
        if (!rc) klog(KLOG_NOTICE, "bootslot: a new kernel at LBA 17 (%u sectors): slot A is the confirmed slot",
                      sectors);
    }
    kmfree(s);
    return rc;
}

/* 1 confirmed now, 0 already the confirmed slot, or -errno and why */
static int confirm(char *why, size_t cap)
{
    blk_dev *d;
    uint32_t sig;
    struct bootslot_block b;
    uint8_t *s = 0;
    int rc;
    if (run_slot < 0) {
        ksnprintf(why, cap, "this start did not come through the kernel slots");
        return -ENODEV;
    }
    if (own_try_runs() && !own_click) {
        ksnprintf(why, cap, "it is the owner's own core: DeviBuilder's \"Keep it\" confirms it");
        return -EPERM;
    }
    if ((rc = lock())) {
        ksnprintf(why, cap, "another slots operation is running");
        return rc;
    }
    if ((rc = usable(&d, &sig, why, cap))) goto out;
    if (!(s = kmalloc(512))) { rc = -ENOMEM; goto out; }
    if ((rc = read_block(d, sig, s, &b)) < 0) {
        ksnprintf(why, cap, "reading LBA %u of /dev/%s: %s", BOOTSLOT_CTL_LBA, d->name, kstrerror(rc));
        goto out;
    }
    if (rc && b.state == BOOTSLOT_ST_TRYING && b.try_slot == (uint32_t)run_slot) {
        if (!boot_valid || b.generation != boot_gen) {
            ksnprintf(why, cap, "slot %c was rewritten since this start", slot_ch(run_slot));
            rc = -ECANCELED;
            goto out;
        }
        b.active = (uint32_t)run_slot;
        b.state = BOOTSLOT_ST_NONE;
        b.try_slot = BOOTSLOT_NONE;
        int own = !strncmp(b.build[run_slot], "own-", 4) || !strncmp(b.build[run_slot], "kept-", 5);    /* it keeps its name */
        if (!own) memset(b.build[run_slot], 0, sizeof b.build[run_slot]);
        if (!own) strlcpy(b.build[run_slot], debug_build_id(), sizeof b.build[run_slot]);
        b.generation++;
        boot_gen = b.generation;
        encode(s, sig, &b);
        if ((rc = put_sector(d, s))) {
            ksnprintf(why, cap, "writing LBA %u of /dev/%s: %s", BOOTSLOT_CTL_LBA, d->name, kstrerror(rc));
            goto out;
        }
        klog(KLOG_NOTICE, "bootslot: slot %c confirmed build %s", slot_ch(run_slot), b.build[run_slot]);
        run_how = BOOTSLOT_BOOT_ACTIVE;
        trywd_off("the core is confirmed");
        rc = 1;
        confirmed_now = 1;
    } else if (b.active == (uint32_t)run_slot) {
        rc = 0;
    } else {
        ksnprintf(why, cap, "this start of slot %c is not the try in progress (active %c, state %s)",
                  slot_ch(run_slot), slot_ch(b.active), st_name(b.state));
        rc = -EINVAL;
    }
out:
    kmfree(s);
    unlock();
    return rc;
}

static void confirmed_tell(void)
{
    if (!confirmed_now) return;
    confirmed_now = 0;
    mod_sets_confirmed();                         /* the older core's kept modules go */
    upd_core_confirmed(tried_build);
}

void bootslot_confirm(void)
{
    char why[160];
    if (confirm(why, sizeof why) < 0) klog(KLOG_WARN, "bootslot: not confirmed: %s", why);
    confirmed_tell();
}

/* ------------------------------------------- the confirmation after a try */
static uint32_t dm_cursor;
static int desk_up;

static int desktop_seen(void)
{
    struct klog_rec r;
    char t[40];
    while (!desk_up && dmesg_read(&dm_cursor, &r, t, sizeof t))
        if (!strncmp(t, "wm: desktop up", 14)) desk_up = 1;
    return desk_up;
}

static void confirm_task(void *arg) { (void)arg; bootslot_confirm(); }

/* twice a second (devupd.c's poller): BOOTSLOT_CONFIRM_S after the desktop is up, and once the updater (the ring-3
 * dv-software) runs on this core: a core that cannot take the next update goes back to the old one */
static uint64_t confirm_at;
static int confirm_over;                        /* it was handed to a task, or given up */
static void confirm_tick(uint64_t now)
{
    if (run_how != BOOTSLOT_BOOT_TRY || confirm_over || own_try_runs() || !desktop_seen()) return;
    if (!confirm_at) {
        long sec = kcmdline_int("bootslot.confirm_s", BOOTSLOT_CONFIRM_S);
        confirm_at = now + (uint64_t)(sec < 1 ? 1 : sec > 3600 ? 3600 : sec) * 1000;
    }
    if (now < confirm_at) return;
    if (!devupd_daemon_up()) {
        if (now - confirm_at < 300000) return;
        klog(KLOG_WARN, "bootslot: the updater never checked in on this core: the try of slot %c is not confirmed",
             slot_ch(run_slot));
    } else if (mod_task_spawn(upd_self, "bootslot", confirm_task, 0, 0) < 0)      /* it writes the drive: not here */
        klog(KLOG_WARN, "bootslot: no task for the confirmation; `bootslot confirm` does it by hand");
    confirm_over = 1;
}

/* a clean restart or power-off (power.c, before anything is
 * synced) of a new core on its try that brought the desktop up: the core
 * works, it confirms itself now.  A restart from the PC (a test boot, the release tool) used to
 * cut the 60 s short, and the start after it went back to the old core while the package list said
 * the new one: Build 111's live patch then met a core without the functions it was made for. */
/* a restart from the Recovery screen says nothing about a core on its try: one more try */
static void try_again(void)
{
    blk_dev *d;
    uint32_t sig;
    struct bootslot_block b;
    char why[160];
    uint8_t *s = kmalloc(512);
    if (s && !usable(&d, &sig, why, sizeof why) && !lock()) {
        if (read_block(d, sig, s, &b) == 1 && b.state == BOOTSLOT_ST_TRYING && b.try_slot == (uint32_t)run_slot) {
            b.state = BOOTSLOT_ST_ARMED;
            b.generation++;
            encode(s, sig, &b);
            int rc = put_sector(d, s);
            klog(KLOG_NOTICE, "bootslot: restart from Recovery: slot %c is tried again%s%s", slot_ch(run_slot), rc ? ": " : "",
                 rc ? kstrerror(rc) : "");
        }
        unlock();
    }
    kmfree(s);
}

static void slot_shutdown(void)
{
    if (run_how != BOOTSLOT_BOOT_TRY) return;
    if (kdisp_in_recovery()) {
        if (recovery_asked()) try_again();
        else klog(KLOG_WARN, "bootslot: the desktop did not come up: the try of slot %c has failed", slot_ch(run_slot));
        return;
    }
    if (own_try_runs()) {
        klog(KLOG_NOTICE, "bootslot: the owner's own core in slot %c was not kept: the next start is the core before it", slot_ch(run_slot));
        return;
    }
    if (!desktop_seen()) {
        klog(KLOG_WARN, "bootslot: restart before the desktop was up: the try of slot %c is not confirmed",
             slot_ch(run_slot));
        return;
    }
    if (!devupd_daemon_up()) {
        klog(KLOG_WARN, "bootslot: restart before the updater checked in: the try of slot %c is not confirmed",
             slot_ch(run_slot));
        return;
    }
    klog(KLOG_NOTICE, "bootslot: a clean shutdown with the desktop up: the try of slot %c confirms itself now",
         slot_ch(run_slot));
    bootslot_confirm();
}

/* --------------------------------------------------------------- /proc/bootslot */
static const char *bid(const struct bootslot_block *b, uint32_t i)
{
    return b->build[i][0] ? b->build[i] : "(no id)";
}

static int bootonce_cmd(struct ptext *t, const char *what);     /* bootonce.c */
static void bootonce_text(struct ptext *t);
/* "this SLOT try|plain|confirmed|none", "once STATE WHY" (bootonce.c), then "why TEXT" when the drive has no slots, else "block valid|none ACTIVE TRY
 * STATE GENERATION" and "slot A|B LBA SECTORS BUILD" for both; on a shared drive "area /dev/PART",
 * on an NVMe drive "extra nvme" */
static void bs_text(struct ptext *t)
{
    struct bootslot_block b;
    char why[200];
    int rc = bootslot_read(&b, why, sizeof why);
    ptext_printf(t, "updater %d\n", devupd_daemon_up());       /* first: dv-recovery --keep waits for it */
    ptext_printf(t, "this %c %s\n", run_slot < 0 ? '-' : slot_ch(run_slot),
                 run_slot < 0 ? "none" : run_how == BOOTSLOT_BOOT_TRY ? "try" : run_how == BOOTSLOT_BOOT_PLAIN ? "plain" : "confirmed");
    bootonce_text(t);
    if (rc < 0) { ptext_printf(t, "why %s\n", why); return; }
    ptext_printf(t, "block %s %c %c %s %u\n", rc ? "valid" : "none", slot_ch(b.active),
                 b.try_slot == BOOTSLOT_NONE ? '-' : slot_ch(b.try_slot), st_name(b.state), b.generation);
    for (uint32_t i = 0; i < 2; i++) ptext_printf(t, "slot %c %u %u %s\n", slot_ch(i), slot_lba(i), b.sectors[i], bid(&b, i));
    blk_dev *d = area_info() ? boot_dev(why, sizeof why) : 0;
    if (d) ptext_printf(t, "area /dev/%s\n", d->name);         /* the sectors above count from its start */
    if (bootslot_wants_extra(d)) ptext_printf(t, "extra nvme\n");      /* each slot has nvme.ko beside its kernel: pkg.c writes a new one there too */
}

/* "confirm": the answer is "1 SLOT" (confirmed now), "0 SLOT" (it was), or why not.  "spare": what was just written into the other
 * slot is not tried: it only lies there (dv-recovery next ext4: both slots hold a kernel that can start from ext4) */
static int bs_cmd(struct ptext *t, char *line)
{
    char why[200] = "";
    if (!strcmp(line, "spare")) {
        int r = take_back(1, why, sizeof why);
        ptext_printf(t, "%s\n", why);
        return r;
    }
    if (!strncmp(line, "once ", 5)) return bootonce_cmd(t, line + 5);         /* "once windows", "once cancel" */
    if (strcmp(line, "confirm")) return -EINVAL;
    int rc = confirm(why, sizeof why);
    if (rc < 0) ptext_printf(t, "%s\n", why);
    else ptext_printf(t, "%d %c\n", rc, slot_ch(run_slot));
    confirmed_tell();
    return rc < 0 ? rc : 0;
}

/* the installer entered the drive it installed with no restart
 * (install.c, after blk_adopt_boot_disk): this start counts as slot A's,
 * confirmed, as the next cold start from the drive will be */
void bootslot_adopt(void)
{
    struct bootslot_block b;
    char why[160];
    if (run_slot >= 0) return;
    run_slot = 0;
    run_how = BOOTSLOT_BOOT_ACTIVE;
    int rc = bootslot_read(&b, why, sizeof why);
    boot_valid = rc == 1;
    boot_gen = boot_valid ? b.generation : 0;
    if (rc < 0) {               /* as a cold start through this stage 2 would be: no slots */
        run_slot = -1;
        klog(KLOG_INFO, "bootslot: off: %s", why);
    } else klog(KLOG_INFO, "bootslot: slot A confirmed (the installer entered the drive)");
}

/* ------------------------------------------------------------------ the start */
static void bootslot_start(void)
{
    const volatile struct bootinfo *p = (const volatile struct bootinfo *)(uintptr_t)BOOTINFO_ADDR;
    struct bootslot_block b;
    char why[160];
    if (p->magic != BOOTINFO_MAGIC || !(p->flags & BI_SLOT) || !(p->flags & BI_DISKBOOT) || p->slot > 1) {
        klog(KLOG_INFO, "bootslot: off: this start did not come through the kernel slots");
        return;
    }
    run_slot = (int)p->slot;
    /* after a core swap the block still tells how the core BEFORE this one was started.  "A try", or "the other slot's
     * try failed", was about that start: this core would call the slot its own try, or report the build that was just
     * put into the other slot (this very one) as failed */
    run_how = handover_active() ? BOOTSLOT_BOOT_ACTIVE : p->slot_boot;
    int rc = bootslot_read(&b, why, sizeof why);
    boot_valid = rc == 1;
    boot_gen = boot_valid ? b.generation : 0;
    char me = slot_ch(run_slot), other = slot_ch(1 - run_slot);
    if (rc < 0)
        klog(KLOG_WARN, "bootslot: slot %c %s (the slots block cannot be read: %s)", me,
             run_how == BOOTSLOT_BOOT_TRY ? "trying" : "confirmed", why);
    else if (run_how == BOOTSLOT_BOOT_PLAIN || !boot_valid)
        klog(KLOG_INFO, "bootslot: slot %c confirmed (no slots block: the kernel at LBA 17, as before)", me);
    else if (run_how == BOOTSLOT_BOOT_TRY)
        klog(KLOG_NOTICE, "bootslot: slot %c trying build %s (confirmed: slot %c build %s); it confirms itself "
             "%ld s after the desktop is up", me, bid(&b, run_slot), other, bid(&b, 1 - run_slot),
             kcmdline_int("bootslot.confirm_s", BOOTSLOT_CONFIRM_S));
    else if (run_how == BOOTSLOT_BOOT_FAILED || run_how == BOOTSLOT_BOOT_LOADERR)
        klog(KLOG_WARN, "bootslot: slot %c confirmed build %s; the try of slot %c (build %s) failed: %s", me,
             bid(&b, run_slot), other, bid(&b, 1 - run_slot),
             run_how != BOOTSLOT_BOOT_FAILED ? "stage 2 could not load it" :
             strstr(crashrec_prev(), TRYWD_WHAT) ? "it hung before the desktop was up, so it was given up and the machine restarted" :
             "it restarted before it was confirmed");
    else if (run_how == BOOTSLOT_BOOT_NOWRITE)
        klog(KLOG_WARN, "bootslot: slot %c confirmed build %s; slot %c is armed but stage 2 could not write the "
             "boot-control sector, so it was not tried", me, bid(&b, run_slot), other);
    else
        klog(KLOG_INFO, "bootslot: slot %c confirmed build %s (slot %c: %u sectors, build %s, state %s)", me,
             bid(&b, run_slot), other, b.sectors[1 - run_slot], bid(&b, 1 - run_slot), st_name(b.state));
    if (rc == 1 && run_how == BOOTSLOT_BOOT_TRY) strlcpy(tried_build, b.build[run_slot], sizeof tried_build);
    if (run_how == BOOTSLOT_BOOT_TRY && fwcfg_on("bootslot.test_reset_try")) {
        /* the update check (QEMU only): a new core that resets before it confirms */
        klog(KLOG_WARN, "bootslot: test: this try resets now (bootslot.test_reset_try=1)");
        power_reboot();
    }
    if ((run_how == BOOTSLOT_BOOT_FAILED || run_how == BOOTSLOT_BOOT_LOADERR) && rc == 1)
        upd_core_try_failed(b.build[1 - run_slot]);
}
