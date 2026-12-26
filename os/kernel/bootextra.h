/* bootextra.h -- the add-on that comes with a kernel slot (docs/nvme-root.md).
 *
 * kernel.bin carries the drivers of the drives most computers start from (bootmods.h), not nvme.ko: the test laptop and the test
 * PC have no use for it at the start, and their kernel.bin stays as it is.  On a drive that DeviOS starts from by NVMe, the end of
 * each kernel slot holds nvme.ko: update.ko writes it with the kernel (bootslot.c), devios.efi checks it and puts it behind the
 * kernel's own archive in memory, where module.c loads it as one of the image's.
 *
 *   slot + BOOTX_AT        struct bootx, one sector
 *   slot + BOOTX_AT + 1    the add-on's bytes
 *
 * It belongs to the kernel beside it (kernel_len, kernel_crc): with another one it is not used, since its ABI could be another. */
#ifndef BOOTEXTRA_H
#define BOOTEXTRA_H
struct blk_dev;
#include <stdint.h>
#include <stddef.h>

#define BOOTX_AT      28672u                    /* sectors from the slot's start: 14 MiB for the kernel, 1 MiB for this */
#define BOOTX_MAX     ((30720u - BOOTX_AT - 1) * 512u)
#define BOOTX_MAGIC   "DVEXTRA1"
struct bootx {
    char     magic[8];                          /* +0 */
    char     name[24];                          /* +8 the add-on's name, as in the archive: "nvme" */
    uint32_t len, crc;                          /* +32 its bytes, their CRC-32 (the GPT's) */
    uint32_t kernel_len, kernel_crc;            /* +40 the kernel.bin of the same slot */
    uint8_t  zero[460];
    uint32_t check;                             /* +508 the sector's 128 words add up to 0 */
};
_Static_assert(sizeof(struct bootx) == 512, "one sector");

/* the CRC-32 of the GPT and of zip; c: 0 to begin, or what the bytes before gave */
static inline uint32_t bootx_crc(uint32_t c, const void *buf, size_t n)
{
    static uint32_t t[256];
    const uint8_t *p = (const uint8_t *)buf;
    if (!t[1])
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t v = i;
            for (int k = 0; k < 8; k++) v = v >> 1 ^ (0xEDB88320u & (0u - (v & 1)));
            t[i] = v;
        }
    c = ~c;
    while (n--) c = c >> 8 ^ t[(c ^ *p++) & 255];
    return ~c;
}
/* the folder name of a kernel's add-ons ("/lib/modules/<16 hex digits>", in every kernel.bin): 17 bytes to out; 0 when there is none */
static inline int bootx_kabi(const void *image, size_t len, char *out)
{
    static const char dir[] = "/lib/modules/";
    const char *p = (const char *)image;
    for (size_t i = 0; i + 13 + 17 < len; i++) {
        int k = 0;
        while (k < 13 && p[i + k] == dir[k]) k++;
        if (k < 13) continue;
        for (k = 0; k < 16; k++) {
            char c = p[i + 13 + k];
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) break;
            out[k] = c;
        }
        if (k < 16) continue;
        out[16] = 0;
        return 1;
    }
    return 0;
}

/* bootslot.c (update.ko).  Does the kernel on this device need nvme.ko beside it: it is an NVMe drive */
int bootslot_wants_extra(struct blk_dev *d);
/* nvme.ko (ko, n) for the kernel im in slot 0 or 1 of d: written, read back.  The gate is open already */
/* messages of nvme_own.c and of the core (bootarea.h) that no release from before the start from an NVMe drive has */
#define KNOWS_KO  "is the drive DeviOS started from"
#define KNOWS_IM  "it has no identity of DeviOS's"
int bootslot_put_extra(struct blk_dev *d, int slot, const uint8_t *im, size_t len, const uint8_t *ko, size_t n, char *why, size_t cap);

static inline uint32_t bootx_sum(const void *sec)
{
    const uint8_t *b = (const uint8_t *)sec;
    uint32_t s = 0;
    for (int i = 0; i < 512; i += 4) s += (uint32_t)b[i] | (uint32_t)b[i + 1] << 8 | (uint32_t)b[i + 2] << 16 | (uint32_t)b[i + 3] << 24;
    return s;
}
#endif
