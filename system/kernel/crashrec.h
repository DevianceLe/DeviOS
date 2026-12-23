/* crashrec.h -- crash reports that survive the restart (crashrec.c has the formats and the markers). RAM:
 * [CR_RAM_BASE, +CR_RAM_LEN) when the BIOS map has usable RAM there; mem.c cuts it out of the arenas before
 * they exist. Disk: CR_SECTORS sectors at CR_LBA of an installed layout-2 AHCI drive (the boot area's free
 * stretch: slot B ends by LBA 61456, the boot-control sector is 65535; */
#ifndef CRASHREC_H
#define CRASHREC_H
#include <stdint.h>

#define CR_RAM_BASE  0x100000000ull     /* 4 GiB: firmware leaves RAM above 4 GiB alone */
#define CR_RAM_LEN   0x20000ull         /* 128 KiB: the canary page, then the record */
#define CR_LBA       65280u
#define CR_SECTORS   128u               /* 64 KiB */
#define CR_PART_MIN  65536u

void crashrec_ram_reserve(uint64_t base);   /* mem.c, from e820_load */
void crashrec_init(void);                   /* kern.c, after vfs_init: report and clear a saved record */
const char *crashrec_prev(void);            /* the reported crash's first line, "" if the last boot left none */
void crashrec_panic_save(const char *what); /* panic.c: interrupts off, the other CPUs halted */

#endif
