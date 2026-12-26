/* ram.c -- part of main.c: DeviOS from one file, all in memory.  Menu entry: "options ram=\EFI\DeviOS\devios.img".
 *
 * "options else-ram=\EFI\DeviOS\devios.img" is the way back: DeviOS on a drive as usual, and when none is there that can start (none installed, an install
 * that was cut off, both kernel slots damaged) this file instead, with nobody at the screen.
 *
 * The file is a MEMDISK image (tools/mkmemdiskimg.sh), the one the test laptop's network start uses: the kernel at LBA 17, the files
 * behind it at the first MiB from LBA 2048 on.  It is read from the partition this program was started from, into memory that the kernel is told to leave
 * alone, and handed over as stage 2's RAM disk (BI_RDISK in kernel/bootinfo.h).  No drive is looked for and none is written: without BI_DISKBOOT the kernel
 * refuses to write to any fixed drive (kernel/blk.c, blk_allow_write). */
#define RAM_MANIFEST_LBA 4000000u                        /* where the kernel looks for the manifest (kernel/addons/disk/mediafs.c) */
#define RAM_MAX          0x40000000ull

static int ram_path(const struct efi_loaded_image *li, const char *key, char16 *to, uint32_t cap)       /* key: "ram=" or "else-ram=" */
{
    const char16 *o = li->options;
    uint32_t n = li->options_size / 2, k = 0, kl = 0;
    while (key[kl]) kl++;
    for (uint32_t i = 0; o && i + kl < n; i++) {
        uint32_t j = 0;
        while (j < kl && o[i + j] == (char16)key[j]) j++;
        if (j < kl || (i && o[i - 1] != ' ')) continue;
        for (i += kl; i < n && o[i] > ' ' && k + 1 < cap; i++) to[k++] = o[i] == '/' ? '\\' : o[i];
        break;
    }
    to[k] = 0;
    return k > 0;
}

static efi_status ram_start(const struct efi_loaded_image *li, char16 *path)
{
    static const struct efi_guid fg = GUID_SIMPLE_FS;
    struct efi_simple_fs *fs = 0;
    struct efi_file *root = 0, *f = 0;
    uint64_t size = 0, a = 0xFFFFFFFFu;
    if (bs->handle_protocol(li->device, &fg, (void **)&fs) || !fs || fs->open_volume(fs, &root) || !root)
        return stop("the partition it was started from cannot be read");
    if (root->open(root, &f, path, 1, 0) || !f) return stop("the file named with ram= in the menu entry is not there");
    if (f->set_position(f, ~0ull) || f->get_position(f, &size) || f->set_position(f, 0)) return stop("the size of its file cannot be read");
    if (size < 4 << 20 || size > RAM_MAX) return stop("its file has a size that cannot be right (%u KB)", (uint32_t)(size / 1024));
    if (bs->allocate_pages(EFI_ALLOC_MAX_ADDRESS, EFI_MT_RESERVED, (size + 4095) / 4096, &a) || a < HIGH_MIN)
        return stop("no %u MB of free memory in one piece below 4 GB", (uint32_t)(size >> 20));
    uint8_t *m = (uint8_t *)a;
    say("Reading %u MB into memory ", (uint32_t)(size >> 20));
    for (uint64_t at = 0; at < size; ) {
        uint64_t n = size - at < 4 << 20 ? size - at : 4 << 20;
        if (f->read(f, &n, m + at) || !n) return stop("its file cannot be read (after %u KB)", (uint32_t)(at / 1024));
        at += n;
        put('.');
    }
    f->close(f);
    root->close(root);
    say("\n");
    const uint8_t *k = m + 17 * 512;
    uint32_t end = rd32(k + 8), lba;
    if (rd32(k + 4) != KERNEL_MAGIC || end <= KERNEL_ADDR || end - KERNEL_ADDR > KERNEL_MAX || end - KERNEL_ADDR + 17 * 512 > size) return stop("there is no kernel in its file");
    ksize = end - KERNEL_ADDR;
    lba = (17 + (ksize + 511) / 512 + 2047) / 2048 * 2048;
    if ((uint64_t)(lba + 32) * 512 > size || !same(m + (uint64_t)lba * 512, "OSDESKMT", 8)) return stop("there are no files behind the kernel in its file");
    memcpy(kbuf, k, ksize);
    b->bi.rd_addr = (uint32_t)a + lba * 512;
    b->bi.rd_lba = RAM_MANIFEST_LBA;
    b->bi.rd_sectors = (uint32_t)(size / 512) - lba;
    b->bi.flags |= BI_RDISK;
    say("From memory: kernel %u KB, files %u MB at %x\n", ksize / 1024, b->bi.rd_sectors / 2048, b->bi.rd_addr);
    return 0;
}
