/* ata.h -- ATA/ATAPI PIO disk access (the kernel's only disk driver). */
#ifndef ATA_H
#define ATA_H
#include <stdint.h>

/* Returns 1 if an ATA disk was found and is usable. */
int  ata_init(void);
/* The base I/O port of the disk we settled on (0x1F0 or 0x170). */
uint16_t ata_base(void);
/* Its capacity in 512-byte sectors (0 if there is no disk). */
uint32_t ata_sectors(void);
/* Its model string, trailing spaces trimmed, into out[41]. */
void ata_model(char *out);
/* Read `nsectors` 512-byte sectors starting at LBA `lba` into dst.
 * This is the hook fat32.c calls (see kernel/fat32.h). 0 on success. */
int  disk_read_lba(uint32_t lba, uint32_t nsectors, void *dst);
/* Read the first sector of the boot medium through the path that serves it
 * (the RAM disk's first LBA on a network boot, LBA 0 on a legacy ATA disk),
 * retrying over a short window. 0 on success, -ENODEV when this boot mode's
 * medium lives on the bus controller (blk_init probes it later), -EIO when a
 * read genuinely failed after the retries. */
int  disk_read_boot_first(uint8_t *out);
#endif