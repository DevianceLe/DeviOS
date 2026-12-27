/* crashrec.h -- crash reports that survive the restart (crashrec.c has the formats and the markers). RAM:
 * [CR_RAM_BASE, +CR_RAM_LEN) when the BIOS map has usable RAM there; mem.c cuts it out of the arenas before
 * they exist. Disk: CR_SECTORS sectors at CR_LBA of an installed layout-2 AHCI drive (the boot area's free
 * stretch: slot B ends by LBA 61456, the boot-control sector is 65535; */
#ifndef CRASHREC_H
#define CRASHREC_H
#include <stdint.h>
#include <stddef.h>

#define CR_RAM_BASE  0x100000000ull     /* 4 GiB: firmware leaves RAM above 4 GiB alone */
#define CR_RAM_LEN   0x20000ull         /* 128 KiB: the canary page, then the record */
#define CR_LBA       65280u
#define CR_SECTORS   128u               /* 64 KiB */
#define CR_PART_MIN  65536u

#define CR_MAGIC    "DVCRASH1"
#define CN_MAGIC    "DVCANRY1"
#define CR_BYTES    (CR_SECTORS * 512u)
#define CR_TEXT     (CR_BYTES - 512u)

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

/* what the two halves share: crashrec.c (the panic, in the core) and crashrec_boot.c (panic.ko) */
struct crashrec {
    uint64_t ram_base;                      /* 0: no RAM area */
    uint64_t boot_id;
    struct blk_dev *disk;                   /* the drive the panic path may write */
    int      no_ram, no_disk;               /* crashrec.ram=0, crashrec.disk=0 */
    char     prev[200];
};
extern struct crashrec crashrec_st;

static inline uint32_t crashrec_fnv(const void *p, size_t n)
{
    const uint8_t *b = p;
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 16777619u; }
    return h;
}

void crashrec_ram_reserve(uint64_t base);   /* mem.c, from e820_load */
void crashrec_init(void);                   /* kern.c, after vfs_init: panic.ko reports and clears a saved record (panic.c) */
const char *crashrec_prev(void);            /* the reported crash's first line, "" if the last boot left none */
void crashrec_panic_save(const char *what); /* panic.c: interrupts off, the other CPUs halted */

#endif
