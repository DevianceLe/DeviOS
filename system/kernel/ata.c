/* ata.c -- minimal ATA PIO master/boot driver.
 *
 * The guest has a single 150 GB bootable disk attached as the primary master
 * (0x1F0).  We still probe all four IDE positions (master/slave of both
 * primary and secondary channels) and pick whichever answered with the
 * largest capacity, so the driver keeps working if the disk is ever moved
 * to another position.
 *
 * RAM disk (bootinfo.h, BI_RDISK): on a network boot (iPXE sanboot) there is
 * no ATA disk behind the image, so the real-hardware stage 2 copies the
 * manifest and file data into RAM through int 13h.  disk_read_lba then serves
 * those LBAs from RAM, and ata_init does not probe the IDE ports at all
 * (a real machine's legacy ports may hold some other disk, or nothing). */
#include "ata.h"
#include "io.h"
#include "bootinfo.h"
#include "blk.h"
#include "klib.h"
#include "disk_int.h"
#include "debug.h"

static uint16_t g_base;
/* drive select byte remembered from ata_init (master=0xE0, slave=0xF0);
 * LBA28 uses bits 0-3 for the high LBA bits */
static uint8_t g_sel;
static int g_present;
static uint32_t g_cap;                  /* capacity in sectors (IDENTIFY words 100-101) */
static uint16_t ident[256];
static const uint8_t *rd_base;          /* RAM disk from stage 2, or 0 */
static uint32_t rd_lba, rd_sectors;
/* every IDE position that answered IDENTIFY (for blk.c: hda, hdb ...) */
static struct { uint16_t base; uint8_t sel; uint32_t cap; char model[41]; } g_found[4];
static int g_nfound;

static void ata_select(uint16_t base, uint32_t lba, uint8_t nsec)
{
    /* Device/head register (QEMU's ATA_DEV_* bits):
     *   bit 6 (0x40) = LBA mode, bits 0-3 = LBA 27:24,
     *   bit 4 (0x10) = drive select (1 = slave!), bits 7,5 = always on.
     * g_sel is 0xE0 (master) / 0xF0 (slave: bit 4) and already carries the
     * always-on bits, so LBA reads are just 0x40 | g_sel | lba_msb. */
    /* LBA28 reaches the first 2^28 sectors (128 GiB); past that the read is
     * LBA48: each taskfile register is written twice, high-order byte first
     * (the drive keeps the previous write as the "high" half), and the
     * device register carries no LBA bits. */
    int ext = lba > 0x0FFFFFFFu - nsec;
    if (ext) {
        outb(base + 2, 0);                         /* count 15:8 */
        outb(base + 3, (uint8_t)(lba >> 24));      /* LBA 31:24 */
        outb(base + 4, 0);                         /* LBA 39:32 */
        outb(base + 5, 0);                         /* LBA 47:40 */
    }
    /* canonical taskfile order: count -> LBA lo/mid/hi -> device/head -> cmd */
    outb(base + 2, nsec);
    outb(base + 3, (uint8_t)(lba & 0xFF));
    outb(base + 4, (uint8_t)((lba >> 8) & 0xFF));
    outb(base + 5, (uint8_t)((lba >> 16) & 0xFF));
    outb(base + 6, (uint8_t)(0x40 | g_sel | (ext ? 0 : (lba >> 24) & 0x0F)));
    io_wait();                          /* 400 ns drive-select settle */
    outb(base + 7, ext ? 0x24 : 0x20);  /* READ SECTORS (EXT) */
    io_wait();                          /* let the command latch before polling */
}

/* Wait until the drive is idle-and-ready (BSY clear, DRDY set) -- the
 * precondition for issuing any new command.  A latched ERR from the
 * *previous* command is irrelevant here (it is re-evaluated when the next
 * command runs), so we deliberately do not fail on it.  Returns 1 on success. */
/* Poll-loop budget.  The first 1000 polls run back to back (a ready disk
 * answers at once); after that each poll first waits 10 us on the PIT, up
 * to ~3 s in all.  The limit is real time, not a count of reads: QEMU
 * finishes resets (and, on a busy host, commands) in its main thread, and
 * with many busy vCPUs that can take longer than a fixed count of fast
 * reads lasts. */
static int poll_more(int *n)
{
    if (++*n <= 1000) return 1;
    if (*n > 1000 + 300000) return 0;
    delay_us(10);
    return 1;
}

static int ata_wait_ready(uint16_t base)
{
    int n = 0;
    while (poll_more(&n)) {
        uint8_t st = inb(base + 7);
        if (!(st & 0x80) && (st & 0x40))
            return 1;                   /* not busy, drive ready */
    }
    return 0;                           /* timed out still busy */
}

static int ata_wait_drq(uint16_t base)
{
    int n = 0;
    uint8_t st = 0;
    /* First wait for BSY to clear: while BSY is set the other status bits
     * are undefined, so checking DRQ early can latch a stale/garbage DRQ
     * and make us read the data port before the transfer really started
     * (which yields all-zero data). */
    while (poll_more(&n)) {
        st = inb(base + 7);
        if (!(st & 0x80)) break;        /* BSY clear */
    }
    if (st & 0x80) {
        dbg_print("ata: wait_drq BSY stuck\n");
        return 0;
    }
    /* now that status is meaningful, wait for DRQ (or ERR) */
    while (poll_more(&n)) {
        st = inb(base + 7);
        if (st & 0x08) return 1;          /* DRQ: data ready */
        if (st & 0x01) break;             /* ERR */
    }
    dbg_print("ata: wait_drq fail st=");
    dbg_hex(st);
    dbg_print(" err=");
    dbg_hex(inb(base + 1));
    dbg_print("\n");
    return 0;
}

/* read one IDENTIFY block from (base,sel); returns 1 on success.  The raw
 * 16-bit words are stored in out[] exactly as the data port yielded them. */
static int ata_identify(uint16_t base, uint8_t sel, uint16_t *out)
{
    outb(base + 6, sel);
    outb(base + 1, 0);
    outb(base + 2, 0); outb(base + 3, 0); outb(base + 4, 0); outb(base + 5, 0);
    outb(base + 7, 0xEC);            /* IDENTIFY DEVICE */
    io_wait();
    uint8_t st = inb(base + 7);
    if (st == 0x00 || st == 0xFF) return 0;   /* no drive there (QEMU reads 0, a floating bus 0xFF) */
    int t = 100000;
    while (--t) { st = inb(base + 7); if (st & 0x08 || st & 0x01) break; }
    if (st & 0x01) return 0;         /* ERR -> no ATA device here (e.g. an ATAPI CD-ROM) */
    if (!(st & 0x08)) return 0;      /* never offered data: nothing answered.  (This
                                      * used to return 1 with out[] unfilled, so a
                                      * missing drive "showed" the previous probe's
                                      * leftover identify data.) */
    for (int w = 0; w < 256; w++) out[w] = inw(base);
    t = 100000;
    while (--t) { st = inb(base + 7); if (!(st & 0x88)) break; }
    return 1;
}

int ata_init(void)
{
    const volatile struct bootinfo *bi = (const volatile struct bootinfo *)(uintptr_t)BOOTINFO_ADDR;
    if (bi->magic == BOOTINFO_MAGIC && (bi->flags & BI_RDISK)) {
        rd_base = (const uint8_t *)(uintptr_t)bi->rd_addr;
        rd_lba = bi->rd_lba;
        rd_sectors = bi->rd_sectors;
        dbg_print("ata: RAM disk from stage 2 at ");
        dbg_hex(bi->rd_addr);
        dbg_print(": LBA ");
        dbg_dec(rd_lba);
        dbg_print(" + ");
        dbg_dec(rd_sectors);
        dbg_print(" sectors; IDE ports not probed\n");
        return 1;
    }
    if (bi->magic == BOOTINFO_MAGIC && (bi->flags & BI_DISKBOOT)) {
        /* booted from the installed disk (AHCI): leave the legacy ports alone */
        dbg_print("ata: booted from disk (DISKBOOT); IDE ports not probed\n");
        return 0;
    }
    /* Probe all four IDE positions and report each one's 48-bit capacity so
     * we can locate the data disk no matter where QEMU attached it. */
    static const uint16_t cand_b[4] = { 0x1F0, 0x1F0, 0x170, 0x170 };
    /* device register: 0xE0 = master, 0xF0 = slave (bit 4 is DRV; the old
     * 0xE1 only set LBA bit 24, so the "slave" probes re-read the master) */
    static const uint8_t  cand_s[4] = { 0xE0,  0xF0,  0xE0,  0xF0  };
    uint32_t best = 0;
    int found = -1;
    int answered = 0;
    /* Retry window: a mechanical drive that has just been powered on may not
     * answer IDENTIFY on the first pass (spin-up, controller reset).  Probe
     * all four positions and, if nothing answered, wait and try again -- up
     * to four passes across about a second -- before concluding there is no
     * legacy disk.  Without this a healthy but merely slow drive is written
     * off and the boot falls back to the RAM disk. */
    for (int pass = 0; pass < 4 && !answered; pass++) {
        if (pass) {
            dbg_print("ata: no IDENTIFY answer, retrying in 250 ms\n");
            delay_us(250000);
        }
        for (int i = 0; i < 4; i++) {
        uint16_t b = cand_b[i];
        uint8_t  s = cand_s[i];
        uint16_t loc[256];
        if (!ata_identify(b, s, loc)) {
            dbg_print("ata: probe "); dbg_hex(b); dbg_print("/"); dbg_hex(s);
            dbg_print(" -> none\n");
            continue;
        }
        answered = 1;
        /* 48-bit capacity lives in words 100-103.  Compute it two ways: raw
         * and with each word byte-swapped, so the byte order is unambiguous. */
        uint32_t cap_raw = 0, cap_swap = 0;
        for (int w = 0; w < 4; w++) {
            uint16_t v = loc[100 + w];
            cap_raw |= (uint32_t)v << (16 * w);
            uint16_t sv = (uint16_t)((v & 0xFF) << 8 | (v >> 8));
            cap_swap |= (uint32_t)sv << (16 * w);
        }
        dbg_print("ata: probe "); dbg_hex(b); dbg_print("/"); dbg_hex(s);
        dbg_print(" capraw="); dbg_hex(cap_raw);
        dbg_print(" capswap="); dbg_hex(cap_swap);
        dbg_print(" w60="); dbg_hex(loc[60]);
        dbg_print(" w61="); dbg_hex(loc[61]);
        dbg_print(" model=");
        /* QEMU stores the identify model string byte-pair-swapped, so the
         * high byte of each word is the real character */
        for (int w = 27; w < 37; w++) {
            dbg_putc((char)(loc[w] >> 8));
            dbg_putc((char)(loc[w] & 0xFF));
        }
        dbg_print("\n");
        /* keep the position reporting the largest capacity.  Numeric IDENTIFY
         * words come off the data port in native order (only the strings are
         * byte-pair swapped): capraw 0x12C00000 sectors is exactly 150 GiB. */
        if (g_nfound < 4) {
            g_found[g_nfound].base = b;
            g_found[g_nfound].sel = s;
            g_found[g_nfound].cap = cap_raw;
            int n = 0;
            for (int w = 27; w < 47; w++) {
                g_found[g_nfound].model[n++] = (char)(loc[w] >> 8);
                g_found[g_nfound].model[n++] = (char)loc[w];
            }
            while (n && g_found[g_nfound].model[n - 1] == ' ') n--;
            g_found[g_nfound].model[n] = 0;
            g_nfound++;
        }
        if (cap_raw > best) {
            best = cap_raw;
            found = i;
            for (int w = 0; w < 256; w++) ident[w] = loc[w];
        }
        }
    }
    if (found < 0) { g_present = 0; return 0; }
    g_base = cand_b[found];
    g_sel  = cand_s[found];
    g_present = 1;
    g_cap = best;
    dbg_print("ata: picked port ");
    dbg_hex(g_base);
    dbg_print(" sel ");
    dbg_hex(g_sel);
    dbg_print(" cap=");
    dbg_hex(best);
    dbg_print("\n");
    /* Software reset of the winning channel: set SRST (bit 2) in the device
     * control register, hold it a few microseconds, clear it (nIEN, bit 1,
     * stays set: we poll, no interrupts), wait for the reset to finish,
     * re-select ours, then wait for BSY clear + DRDY.
     * Our drive is selected BEFORE the reset: QEMU performs SRST later, in
     * its main thread, and until then the drives read BSY -- and a drive
     * register write while the selected drive is busy is ignored.  The probe
     * above left the (empty) slave selected, so on a busy host the old
     * select-after-reset was dropped and every status read came from the
     * empty slave (0x00): "ata: reset fail", then no disk at all.
     * (The old code wrote 0xEF to the command register -- that is SET
     * FEATURES with whatever the features register held, not a reset.) */
    {
        uint16_t ctrl = (g_base == 0x1F0) ? 0x3F6 : 0x376;
        outb(g_base + 6, g_sel);         /* select ours while it can be */
        io_wait();
        outb(ctrl, 0x06);                /* SRST | nIEN */
        delay_us(10);
        outb(ctrl, 0x02);                /* release reset, keep nIEN */
        delay_us(2000);
        int n = 0;
        while (poll_more(&n) && (inb(g_base + 7) & 0x80)) { }   /* reset done */
        outb(g_base + 6, g_sel);
        io_wait();
    }
    {
        int n = 0;
        uint8_t st = 0;
        while (poll_more(&n)) {
            st = inb(g_base + 7);
            if (!(st & 0x80) && (st & 0x40)) break;
        }
        if (!(st & 0x40) || (st & 0x80)) {
            dbg_print("ata: reset fail st=");
            dbg_hex(st);
            dbg_print(" err=");
            dbg_hex(inb(g_base + 1));
            dbg_print("\n");
        } else {
            dbg_print("ata: soft reset ok\n");
        }
    }
    return 1;
}

uint16_t ata_base(void) { return g_base; }
uint32_t ata_sectors(void) { return g_present ? g_cap : 0; }

void ata_model(char *out)
{
    /* IDENTIFY words 27-46: 40 characters, two per word, high byte first,
     * padded with spaces */
    int n = 0;
    for (int w = 27; w < 47 && g_present; w++) {
        out[n++] = (char)(ident[w] >> 8);
        out[n++] = (char)ident[w];
    }
    while (n && out[n - 1] == ' ') n--;
    out[n] = 0;
}

static int pio_read(uint16_t base, uint8_t sel, uint32_t lba, uint32_t nsectors, uint8_t *d);

int disk_read_lba(uint32_t lba, uint32_t nsectors, void *dst)
{
    uint8_t *d = (uint8_t *)dst;
    if (rd_base) {
        if (lba < rd_lba || nsectors > rd_sectors || lba - rd_lba > rd_sectors - nsectors)
            return -1;                  /* outside what stage 2 copied */
        const uint8_t *s = rd_base + (uintptr_t)(lba - rd_lba) * 512;
        for (uint32_t i = 0; i < nsectors * 512; i++) d[i] = s[i];
        return 0;
    }
    if (!g_present) return -1;
    return pio_read(g_base, g_sel, lba, nsectors, d);
}

/* Read the first sector of the boot medium through the path that actually
 * serves it, retrying over a window so a slow-spinning drive is not written
 * off on one miss.  This is what the boot sanity check and the install path
 * ask for; disk_read_lba(0,...) is the wrong question on this machine (the
 * RAM disk starts at MANIFEST_LBA, and a disk boot leaves the legacy ports
 * unprobed because the drive is on the bus controller), so it always returned
 * -1 here and was read as "the drive read fails".  Returns 0 on success,
 * -ENODEV when there is no medium for this boot mode to read, -EIO when a
 * read genuinely failed after the retries. */
int disk_read_boot_first(uint8_t *out)
{
    if (rd_base) {
        /* network boot: the stage-2 RAM disk's first LBA is rd_lba, not 0 */
        for (int i = 0; i < 3; i++)
            if (disk_read_lba(rd_lba, 1, out) == 0) return 0;
        return -EIO;
    }
    if (!g_present)
        return -ENODEV;                 /* disk boot: the boot disk is on the
                                           bus controller (AHCI); blk_init
                                           probes and registers it later */
    for (int i = 0; i < 3; i++)
        if (pio_read(g_base, g_sel, 0, 1, out) == 0) return 0;
    return -EIO;
}

/* PIO read from any IDE position (the drive select byte is per call) */
static int pio_read(uint16_t base, uint8_t sel, uint32_t lba, uint32_t nsectors, uint8_t *d)
{
    uint8_t keep_sel = g_sel;
    uint16_t g_base = base;
    g_sel = sel;
    /* another drive than the last one read on this channel (hdb after hda,
     * or the probe left the absent slave selected): select it first, since
     * the status register only answers for the selected drive */
    static uint8_t chan_sel[2];
    int ch = base != 0x1F0;
    if (chan_sel[ch] != sel) {
        outb(base + 6, sel);
        for (int i = 0; i < 4; i++) io_wait();      /* > 400 ns select settle */
        chan_sel[ch] = sel;
    }
    while (nsectors) {
        uint8_t chunk = nsectors > 255 ? 255 : (uint8_t)nsectors;
        /* wait until the drive is idle-and-ready before selecting it */
        if (!ata_wait_ready(g_base)) {
            dbg_print("ata: not ready lba=");
            dbg_hex(lba);
            dbg_print(" st=");
            dbg_hex(inb(g_base + 7));
            dbg_print("\n");
            g_sel = keep_sel;
            return -1;
        }
        ata_select(g_base, lba, chunk);
        /* The ATA/ATAPI transfer (and QEMU's IDE model, which reads the image
         * one sector at a time via req_nb_sectors=1) only re-asserts DRQ once
         * the drive has actually fetched the *next* sector, and the data port
         * reads as 0 whenever DRQ is clear.  So we must wait for DRQ before
         * EVERY sector.  Bursting a whole multi-sector read after a single
         * DRQ wait races the drive: sector 1 is fine but every sector after
         * it is pulled before it is armed, yielding zeros -- the exact
         * intermittent "read succeeds but returns zeros" wallpaper bug. */
        for (uint8_t s = 0; s < chunk; s++) {
            if (!ata_wait_drq(g_base)) { g_sel = keep_sel; return -1; }
            for (int w = 0; w < 256; w++) {
                uint16_t v = inw(g_base);          /* DATA */
                *d++ = (uint8_t)(v & 0xFF);
                *d++ = (uint8_t)(v >> 8);
            }
            lba++;
            nsectors--;
        }

        debug_heartbeat();
    }
    g_sel = keep_sel;
    return 0;
}

/* ---------------------------------------------------------------- blk.h
 * blk_init registers what ata_init found: the RAM disk stage 2 made as ram0
 * (read-only, the boot medium; its LBA 0 is the boot image's MANIFEST LBA),
 * else every IDE disk, the one ata_init picked first (hda: the boot disk,
 * which holds the manifest) and any others after it.  IDE disks are only
 * read: there is no PIO write path, so the write gate can never open them. */
static blk_dev ata_devs[4], ram_dev;

static int ram_read(blk_dev *d, uint64_t lba, uint32_t count, void *buf)
{
    (void)d;
    if (lba >= rd_sectors || count > rd_sectors - lba) return -EIO;
    memcpy(buf, rd_base + lba * 512, (size_t)count * 512);
    return 0;
}
static int ide_read(blk_dev *d, uint64_t lba, uint32_t count, void *buf)
{
    int i = (int)(d - ata_devs);
    if (lba + count > 0xFFFFFFFFull) return -EIO;
    return pio_read(g_found[i].base, g_found[i].sel, (uint32_t)lba, count, buf) ? -EIO : 0;
}
static const struct blk_ops ram_ops = { ram_read, 0, 0 };
static const struct blk_ops ide_ops = { ide_read, 0, 0 };

void ata_blk_register(void)
{
    if (rd_base) {
        ram_dev.bus = BLK_BUS_RAM;
        ram_dev.flags = BLK_READONLY | BLK_BOOT;
        ram_dev.sector_size = 512;
        ram_dev.sectors = rd_sectors;
        strlcpy(ram_dev.model, "stage-2 RAM disk", sizeof ram_dev.model);
        ram_dev.ops = &ram_ops;
        blk_register(&ram_dev);
        return;
    }
    if (!g_present) return;
    for (int pass = 0; pass < 2; pass++)
        for (int i = 0; i < g_nfound; i++) {
            int primary = g_found[i].base == g_base && g_found[i].sel == g_sel;
            if (primary != !pass) continue;
            blk_dev *d = &ata_devs[i];
            d->bus = BLK_BUS_ATA;
            /* the disk the BIOS booted (unless stage 2 says it was another) */
            d->flags = primary && !blk_booted_from_disk() ? BLK_BOOT : 0;
            d->sector_size = 512;
            d->sectors = g_found[i].cap;
            strlcpy(d->model, g_found[i].model, sizeof d->model);
            d->ops = &ide_ops;
            blk_register(d);
        }
}
