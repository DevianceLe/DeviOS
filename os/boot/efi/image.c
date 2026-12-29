/* image.c -- part of main.c: DeviOS whose drive is one file on Windows' C: (kernel/imgmap.h).
 *
 * The firmware entry "DeviOS" (efibootmgr, from Linux: tools/imgroot/prepare.sh) says
 *     image=\EFI\DeviOS\devios.map else-ram=\EFI\DeviOS\devios.img
 * The map lies beside this program.  It is read, found whole, the drive it names is found by its GPT's disk GUID (exactly one,
 * an NVMe one), and the map is checked against that drive: NTFS's own records of the file, run by run, and Windows' log
 * (imgmap_check).  Only then the file becomes a drive here (im_disk: every sector goes to the map's pieces, never elsewhere), and
 * the rest of this program starts DeviOS from it as from a drive of its own: the GPT inside the file, the boot partition there,
 * its slots, its two writes (the slot's try, the line at 65500).  The kernel gets the map too (BI_IMAGE, struct img_info), in
 * memory that the E820 block calls reserved, also when it does not fit, and checks it once more (nvme_img.c).
 *
 * No DeviOS in the file yet (before the install), or a map that does not fit: the reason on the screen, and with else-ram= the
 * start from memory.  A map that fits goes along to that start too, so its installer can write the file
 * (dv-install --hand --drive 'DeviOS image|img-...'); "ram=... image=..." does the same on purpose. */

static uint8_t *im_map;                         /* the map, in reserved memory */
static struct efi_block_io *im_real;            /* the drive the file lies on */
static struct efi_block_io im_disk;             /* the file as a drive */
static struct efi_block_media im_media;

static int im_rd(void *ctx, uint64_t lba, uint32_t n, void *buf) { return disk_read((struct efi_block_io *)ctx, lba, n, buf); }

/* bytes at sector lba of the file, piece by piece; nothing outside the map's pieces, nothing outside the NTFS partition */
static efi_status im_rw(uint64_t lba, uint64_t bytes, uint8_t *p, int wr)
{
    const struct imgmap_head *h = (const struct imgmap_head *)im_map;
    uint64_t n = bytes / 512;
    if (!im_real || bytes % 512 || lba > im_media.last_block || n > im_media.last_block + 1 - lba) return EFI_ERR(2);
    while (n) {
        uint64_t at, left;
        if (imgmap_at(im_map, lba, &at, &left)) return EFI_ERR(7);
        uint64_t k = n < left ? n : left;
        if (at < h->part_lba || at + k > h->part_lba + h->part_sectors) return EFI_ERR(7);
        efi_status e = wr ? im_real->write(im_real, im_real->media->id, at, k * 512, p) : im_real->read(im_real, im_real->media->id, at, k * 512, p);
        if (e) return e;
        lba += k; n -= k; p += k * 512;
    }
    return 0;
}
static efi_status EFIAPI im_read(struct efi_block_io *d, uint32_t id, uint64_t lba, uint64_t bytes, void *to)
{
    (void)d; (void)id;
    return im_rw(lba, bytes, (uint8_t *)to, 0);
}
static efi_status EFIAPI im_write(struct efi_block_io *d, uint32_t id, uint64_t lba, uint64_t bytes, const void *from)
{
    (void)d; (void)id;
    return im_rw(lba, bytes, (uint8_t *)(uint64_t)from, 1);
}
static efi_status EFIAPI im_flush(struct efi_block_io *d)
{
    (void)d;
    return im_real ? im_real->flush(im_real) : EFI_ERR(2);
}

/* the drive with the map's GPT disk GUID: exactly one, with 512-byte sectors; its handle in *h */
static struct efi_block_io *im_drive(const uint8_t *guid, efi_handle *it, const char **why)
{
    static const struct efi_guid bg = GUID_BLOCK_IO;
    efi_handle *h = (efi_handle *)b->map;
    uint64_t size = sizeof b->map;
    struct efi_block_io *found = 0;
    int n = 0;
    *why = "the drive the map names is not in the computer";
    if (bs->locate_handle(EFI_LOCATE_BY_PROTOCOL, &bg, 0, &size, h)) return 0;
    for (uint64_t i = 0; i < size / sizeof *h; i++) {
        struct efi_block_io *d;
        if (bs->handle_protocol(h[i], &bg, (void **)&d) || !d || !d->media) continue;
        struct efi_block_media *m = d->media;
        if (m->logical_partition || !m->present || m->block_size != 512 || disk_read(d, 1, 1, b->sect)) continue;
        if (!same(b->sect, "EFI PART", 8) || !same(b->sect + 56, guid, 16)) continue;
        found = d;
        *it = h[i];
        n++;
    }
    if (n > 1) { *why = "two drives have the GPT that the map names: one is a copy. Take it out"; return 0; }
    return found;
}

/* The kernel checks it again (nvme_img.c): Windows' drive becomes read only, and the file a device only when it fits.
 * IMG_F_START only when this start comes from the file. */
static void image_hand(uint64_t size)
{
    b->ii.magic = IMG_INFO_MAGIC;
    b->ii.bytes = sizeof b->ii;
    b->ii.map_addr = (uint64_t)im_map;
    b->ii.map_len = (uint32_t)size;
    b->ii.flags = 0;
    b->bi.flags |= BI_IMAGE;
}
/* the map in im_map (size bytes, whole) against drive d; then the file is a drive */
static const char *image_on(uint64_t size, struct efi_block_io *d)
{
    const struct imgmap_head *m = (const struct imgmap_head *)im_map;
    struct imgmap_seen seen;
    image_hand(size);
    const char *w = imgmap_check(im_map, im_rd, d, kbuf, 1, &seen);
    if (w) return w;
    im_real = d;
    im_media.id = 0;
    im_media.present = 1;
    im_media.read_only = d->media->read_only;
    im_media.block_size = 512;
    im_media.io_align = d->media->io_align;
    im_media.last_block = m->sectors - 1;
    im_disk.revision = d->revision;
    im_disk.media = &im_media;
    im_disk.read = im_read;
    im_disk.write = im_write;
    im_disk.flush = im_flush;
    say("DeviOS's image file: %u GB in %u pieces, the map fits%s\n", (uint32_t)(m->sectors / 1953125), m->nruns,
        !seen.dirty ? "" : m->fs == IMGMAP_FS_EXT4 ? " (its ext4 noted errors once)" : " (C: carries the dirty mark)");
    return 0;
}

/* the map named with image=: read, found whole, its drive found and the map checked against it.  0, or why not */
static const char *image_load(const struct efi_loaded_image *li, const char16 *path)
{
    static const struct efi_guid fg = GUID_SIMPLE_FS;
    struct efi_simple_fs *fs = 0;
    struct efi_file *root = 0, *f = 0;
    uint64_t size = 0, a = 0xFFFFFFFFu, n;
    efi_handle h = 0;
    const char *w;
    if (bs->handle_protocol(li->device, &fg, (void **)&fs) || !fs || fs->open_volume(fs, &root) || !root) return "the partition it was started from cannot be read";
    if (root->open(root, &f, path, 1, 0) || !f) return "the file named with image= is not there";
    if (f->set_position(f, ~0ull) || f->get_position(f, &size) || f->set_position(f, 0)) return "the size of its map cannot be read";
    if (size < 512 + 16 || size > IMGMAP_MAX_BYTES) return "its map has a size that cannot be right";
    if (bs->allocate_pages(EFI_ALLOC_MAX_ADDRESS, EFI_MT_RESERVED, (size + 4095) / 4096, &a) || a < HIGH_MIN) return "no free memory for its map";
    im_map = (uint8_t *)a;
    n = size;
    if (f->read(f, &n, im_map) || n != size) return "its map cannot be read";
    f->close(f);
    root->close(root);
    if (size >= 512 && same(im_map, IMGMAP_MAGIC, 8)) image_hand(size);                 /* the kernel names Windows' drive by it, whatever comes */
    if ((w = imgmap_bad(im_map, size))) return w;
    struct efi_block_io *d = im_drive(((const struct imgmap_head *)im_map)->disk_guid, &h, &w);
    if (!d) return w;
    if (!is_nvme(dev_path(h))) return "its drive is not an NVMe drive";
    return image_on(size, d);
}
/* DeviOS in the file, as on a drive of its own (shared_area, main.c) */
static efi_status image_find(void)
{
    struct area_info ai;
    memset(&ai, 0, sizeof ai);
    no_why = 0;
    uint32_t sig = shared_area(&im_disk, &ai);
    if (!sig && no_why) return stop("partition %u in its image file looks like its boot partition, but %s", no_part, no_why);
    if (!sig) return stop("there is no DeviOS in its image file yet (it is installed from memory: docs/image-root.md)");
    disk = &im_disk;
    base = ai.area_lba;
    ai.bus = AREA_BUS_NVME;
    b->ai = ai;
    b->bi.disk_sig = sig;
    b->bi.flags |= BI_DISKBOOT | BI_AREA;
    b->ii.flags |= IMG_F_START;
    say("DeviOS's drive: %x, in its image file\n", sig);
    return 0;
}
