/* nvme_img.c -- part of nvme.c: DeviOS's drive is one file on another system's NTFS drive (image-root, kernel/imgmap.h).
 *
 * devios.efi read the map (EFI/DeviOS/devios.map), checked it against the drive, and handed it over: BI_IMAGE and struct
 * img_info.  Here, when the drive that the map names comes up:
 *   1. THE DRIVE BECOMES READ ONLY (BLK_READONLY), all of it and its partitions: Windows' partitions, NTFS's records and the
 *      EFI partition are never written by DeviOS, whoever asks (blk.c refuses every rule of its gate for it, install.ko does
 *      not offer it, nvme.ko's own write gate never opens).  That holds even when the map turns out not to fit.
 *   2. The map is checked against the drive once more (imgmap_check: GPT, NTFS, the file's MFT record and every run, Windows' log).
 *   3. It fits: /dev/nvme<c>img1, model IMGMAP_MODEL, is the file.  Its sector v is the file's sector v, and a read or write of
 *      it goes to the map's pieces on the drive and nowhere else (img_io; the pieces lie inside the NTFS partition, imgmap_bad).
 *   4. On a start from the image (IMG_F_START) nvme_own.c asks the same as of a drive of DeviOS's own: the GPT inside the file,
 *      DeviOS's boot partition there, its identity and the root's ext4 UUID.  Only then the device gets BLK_BOOT, and blk.c's gate
 *      opens for "root" on its two partitions only (foreign()).  On a start from memory the installer's gate (install.ko) is the one
 *      way to write it: `dv-install --hand --drive 'DeviOS image|img-...'`.
 * Without BI_IMAGE this file does nothing. */
#include "bootarea.h"
#include "imgmap.h"

struct nvimg {
    blk_dev dev;                    /* the file: nvme<c>img1 */
    struct nvns *ns;                /* the drive it lies on */
    uint64_t *vstart;               /* the file's sector where each of the map's pieces begins */
    int reg;
};
static struct nvimg *img;           /* the one image, or 0 */
static uint8_t *img_map;            /* the map that devios.efi handed over, copied and whole; 0: none */
static uint8_t img_disk[16];        /* the disk GUID its head names (also when the rest of it is not usable) */
static int img_looked, img_named;   /* the hand-over was looked at; img_disk holds a GUID */
static int own_write(struct nvns *ns, uint64_t lba, uint32_t count, const void *buf, int flush);    /* nvme_own.c */
static int host_io(struct nvimg *m, uint64_t lba, uint32_t count, uint8_t *b, int wrt);              /* nvme.c */
static uint64_t host_view_root(void);                    /* nvme.c: ~0, no view */
static int host_win_dev(blk_dev *d);                     /* nvme.c */

static const struct img_info *img_handed(void)
{
    const volatile struct bootinfo *b = (const volatile struct bootinfo *)(uintptr_t)BOOTINFO_ADDR;
    const struct img_info *i = (const struct img_info *)(uintptr_t)IMG_INFO_ADDR;
    if (b->magic != BOOTINFO_MAGIC || !(b->flags & BI_IMAGE) || i->magic != IMG_INFO_MAGIC || i->bytes < sizeof *i) return 0;
    if (i->map_len < 512 || i->map_len > IMGMAP_MAX_BYTES || !i->map_addr || i->map_addr + i->map_len > 0x100000000ull) return 0;
    return i;
}
static int img_start(void)
{
    const struct img_info *i = img_handed();
    return i && (i->flags & IMG_F_START);
}

/* the hand-over, once: copied out of the reserved memory, and found whole */
static void img_take(void)
{
    const struct img_info *i = img_handed();
    if (img_looked || !i) return;
    img_looked = 1;
    uint8_t *m = kmalloc(i->map_len);
    if (!m) return;
    memcpy(m, (const void *)(uintptr_t)i->map_addr, i->map_len);
    if (!memcmp(m, IMGMAP_MAGIC, 8)) { memcpy(img_disk, ((const struct imgmap_head *)m)->disk_guid, 16); img_named = 1; }
    const char *w = imgmap_bad(m, i->map_len);
    if (w) {
        klog(KLOG_ERR, "nvme: the map of DeviOS's image file is not usable: %s", w);
        kmfree(m);
        return;
    }
    img_map = m;
}

static int img_rd(void *ctx, uint64_t lba, uint32_t n, void *buf) { return rw_ns(ctx, lba, n, buf, 0); }

/* the piece that holds sector v of the file */
static uint32_t img_piece(const struct nvimg *m, uint64_t v)
{
    uint32_t lo = 0, hi = ((const struct imgmap_head *)img_map)->nruns - 1;
    while (lo < hi) {
        uint32_t mid = (lo + hi + 1) / 2;
        if (m->vstart[mid] <= v) lo = mid; else hi = mid - 1;
    }
    return lo;
}

/* count sectors of the file from lba: each piece to the drive's own sectors.  img_io asks the image's gate first; img_log (below)
 * writes its one place without it */
static int img_pieces(struct nvimg *m, uint64_t lba, uint32_t count, uint8_t *b, int wrt)
{
    const struct imgmap_head *h = (const struct imgmap_head *)img_map;
    const struct imgmap_run *r = imgmap_runs(img_map);
    if (lba > h->sectors || count > h->sectors - lba) return -EINVAL;   /* the file's */
    while (count) {
        uint32_t i = img_piece(m, lba);
        uint64_t off = lba - m->vstart[i], k = r[i].sectors - off, at = r[i].lba + off;
        if (k > count) k = count;
        if (off >= r[i].sectors || at < h->part_lba || at + k > h->part_lba + h->part_sectors) return -EIO;     /* imgmap_bad saw to it: once more */
        int rc = rw_ns(m->ns, at, (uint32_t)k, b, wrt);
        if (rc) return rc;
        lba += k; count -= (uint32_t)k; b += k * 512;
    }
    return 0;
}
static int img_io(blk_dev *d, uint64_t lba, uint32_t count, uint8_t *b, int wrt)
{
    if (wrt && gate_shut(d)) return -EROFS;
    if (host_view_root() != ~0ull) return host_io(d->drv, lba, count, b, wrt);
    return img_pieces(d->drv, lba, count, b, wrt);
}
static int i_read(blk_dev *d, uint64_t lba, uint32_t count, void *buf) { return img_io(d, lba, count, buf, 0); }
static int i_write(blk_dev *d, uint64_t lba, uint32_t count, const void *buf) { return img_io(d, lba, count, (uint8_t *)(uintptr_t)buf, 1); }

/* THE LOG IN THE FILE (imgmap.h, IMGLOG_LBA): the kernel log's last IMGLOG_TEXT bytes into the file's sectors 40..2047, in any start
 * whose map fits, gate or not: that place is DeviOS's own and nothing else's (the GPT the installer writes ends at sector 33, its
 * first partition begins at 2048).  The note goes into the log first, so it is in what is written.  0 or why not */
static uint32_t img_log_seq;
static const char *img_log(const char *note, int net)
{
    if (!img) return "there is no image file (no map was handed over, or it does not fit)";
    uint8_t *b = kzalloc((IMGLOG_END - IMGLOG_LBA) * 512u);
    if (!b) return "out of memory";
    struct imglog_head *h = (struct imglog_head *)b;
    if (note && note[0]) klog(KLOG_NOTICE, "nvme: into the image file's log: %s", note);
    char *w = 0;
    size_t wn = 0;
    if (net && !vfs_read_all("/proc/netwhy", (void **)&w, &wn, 4096) && w) {          /* why the network does not work, line by line */
        for (char *l = w, *e; l && *l; l = e ? e + 1 : 0) {
            if ((e = strchr(l, '\n'))) *e = 0;
            klog(KLOG_NOTICE, "nvme: netwhy: %s", l);
        }
    }
    kmfree(w);
    char line[1024];                                       /* dmesg's records (not klog_read */
    struct klog_rec rec;
    uint32_t cur = 0, n = 0;
    while (dmesg_read(&cur, &rec, line, sizeof line) > 0 && n + sizeof line + 24 < IMGLOG_TEXT)
        n += (uint32_t)ksnprintf((char *)b + 512 + n, IMGLOG_TEXT - n, "[%5u.%03u] %s\n", rec.ts_ms / 1000, rec.ts_ms % 1000, line);
    memcpy(h->magic, IMGLOG_MAGIC, 8);
    h->version = 1;
    h->len = n;
    h->seq = ++img_log_seq;
    h->up_ms = clock_ms();
    if (note) strlcpy(h->note, note, sizeof h->note);
    int rc = img_pieces(img, IMGLOG_LBA, 1 + (n + 511) / 512, b, 1);
    if (!rc) rc = ns_flush(img->ns);
    kmfree(b);
    return rc ? "the drive did not take it" : 0;
}
static int i_flush(blk_dev *d) { return gate_shut(d) ? -EROFS : ns_flush(((struct nvimg *)d->drv)->ns); }
/* blk.h: the crash report, through nvme_own.c's queue pair on the drive below, piece by piece */
static int i_panic_write(blk_dev *d, uint64_t lba, uint32_t count, const void *buf)
{
    struct nvimg *m = d->drv;
    const struct imgmap_run *r = imgmap_runs(img_map);
    const uint8_t *b = buf;
    if (!(d->flags & BLK_BOOT) || !(d->flags & BLK_WRITABLE)) return -ENODEV;
    if (!count || count > 128 || ((uintptr_t)buf & 3) || lba >= d->sectors || count > d->sectors - lba) return -EINVAL;
    if (lba + count > host_view_root() || lba + count > ((const struct imgmap_head *)img_map)->sectors) return -EINVAL;   /* the file's sectors only */
    while (count) {
        uint32_t i = img_piece(m, lba);
        uint64_t off = lba - m->vstart[i], k = r[i].sectors - off;
        if (k > count) k = count;
        int rc = own_write(m->ns, r[i].lba + off, (uint32_t)k, b, k == count);
        if (rc) return rc;
        lba += k; count -= (uint32_t)k; b += k * 512;
    }
    return 0;
}
static const struct blk_ops iops = { i_read, i_write, i_flush, i_panic_write };

/* the device for the file on namespace s, from the map that was checked: 1, or 0 (no memory) */
static int img_make(struct nvc *c, struct nvns *s)
{
    const struct imgmap_head *h = (const struct imgmap_head *)img_map;
    const struct imgmap_run *r = imgmap_runs(img_map);
    struct nvimg *m = kzalloc(sizeof *m);
    uint64_t *vs = kmalloc(8 * (size_t)h->nruns), v = 0;
    if (!m || !vs) { kmfree(m); kmfree(vs); return 0; }
    for (uint32_t i = 0; i < h->nruns; i++) { vs[i] = v; v += r[i].sectors; }
    blk_dev *d = &m->dev;
    ksnprintf(d->name, sizeof d->name, "nvme%dimg1", c->no);
    d->bus = BLK_BUS_NVME;
    d->sector_size = 512;
    d->sectors = h->sectors;
    strlcpy(d->model, IMGMAP_MODEL, sizeof d->model);
    ksnprintf(d->serial, sizeof d->serial, "img-%02x%02x%02x%02x%02x%02x%02x%02x", h->uuid[0], h->uuid[1], h->uuid[2], h->uuid[3],
              h->uuid[4], h->uuid[5], h->uuid[6], h->uuid[7]);
    d->ops = &iops;
    d->drv = m;
    m->ns = s;
    m->vstart = vs;
    img = m;
    return 1;
}

/* A drive came up (or all of them, on a start from the image): is the map's file on it?  Then that drive is read only, and the
 * device is made when the map still fits.  Reads only. */
static void img_attach(struct nvc *c)
{
    img_take();
    if (!img_named || img) return;
    for (int k = 0; k < c->nns; k++) {
        struct nvns *s = &c->ns[k];
        uint8_t *b = kmalloc(IMGMAP_BUF);
        struct imgmap_seen seen;
        if (!b) return;
        if (rw_ns(s, 1, 1, b, 0) || memcmp(b, "EFI PART", 8) || memcmp(b + 56, img_disk, 16)) { kmfree(b); continue; }
        s->dev.flags |= BLK_READONLY;
        klog(KLOG_NOTICE, "nvme: %s holds DeviOS's image file: the drive is read only (DeviOS writes the file's pieces only)", s->dev.name);
        const char *w = !img_map ? "its map is not usable" : s->shift ? "the drive has sectors of 4096 bytes" : imgmap_check(img_map, img_rd, s, b, 1, &seen);
        kmfree(b);
        if (w) {
            klog(KLOG_ERR, "nvme: the image file on %s is not used: %s", s->dev.name, w);
            return;
        }
        if (img_make(c, s))
            klog(KLOG_NOTICE, "nvme: %s is DeviOS's image file on %s: %llu MiB in %u pieces (%u in its file system%s), the map fits%s", img->dev.name, s->dev.name,
                 (unsigned long long)(img->dev.sectors / 2048), ((const struct imgmap_head *)img_map)->nruns, seen.pieces,
                 seen.list ? ", in several MFT records" : "",
                 !seen.dirty ? "" : ((const struct imgmap_head *)img_map)->fs == IMGMAP_FS_EXT4 ? "; its ext4 noted errors once" : "; C: carries the dirty mark");
        return;
    }
}

/* image-root on ext4: the partition with the ext4 that holds the image file (the other system's root) is mounted read only like any
 * Linux on an NVMe drive (show_linux), at /media/host: its files can be read, its VM disks used as bases that are never written.
 * The drive is BLK_READONLY, so nothing of it is written whoever asks */
static const char *img_host_name(blk_dev *d)
{
    const struct imgmap_head *h = (const struct imgmap_head *)img_map;
    if (host_win_dev(d)) return "host";
    if (!h || h->fs != IMGMAP_FS_EXT4 || !d || !d->parent || !(d->parent->flags & BLK_READONLY)) return 0;
    return d->start_lba == h->part_lba && d->sectors == h->part_sectors ? "host" : 0;
}

/* the image's device after its drive's (bring_up; own_decide registers it itself) */
static void img_register(struct nvc *c)
{
    if (img && !img->reg && img->ns->c == c && !blk_register(&img->dev)) img->reg = 1;
}

static void host_free(void);                             /* nvme.c */
static void img_free(void)
{
    host_free();
    if (img) { kmfree(img->vstart); kmfree(img); img = 0; }
    kmfree(img_map);
    img_map = 0;
}
