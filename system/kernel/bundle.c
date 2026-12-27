/* bundle.c -- the archive at the end of the core's image
 * (bootmods.h: the drivers a start needs before the drive can be read, and
 * the symbol table): is it whole, and where is an entry in it.  module.c
 * loads the drivers, ksyms.c reads the table where it lies.
 *
 * No heap, no locks, nothing written: any CPU at any time, the panic path
 * included.  The bytes stay where stage 2 put them: [__bootmods, 32 MiB)
 * belongs to no arena (linker.ld). */
#include "bootmods.h"
#include "klib.h"

extern const uint8_t __kernel_start[], __bootmods[];

/* the archive's entries; *n of them.  0: *n is 0 (this image has none) or 1
 * (it is damaged) */
static const uint8_t *entries(uint32_t *n)
{
    /* the archive's end from the image's own header (pm.asm: +8, stage 2 loaded
     * up to there), not from a link-time symbol: so the core's code does not
     * change when only a boot module does */
    const uint8_t *b = __bootmods, *e = (const uint8_t *)(uintptr_t)get_le32(__kernel_start + 8);
    const uint8_t *t = e - BOOTMODS_TRAILER;
    size_t total = e > b ? (size_t)(e - b) : 0;
    *n = 0;
    if (total < BOOTMODS_TRAILER) return 0;
    *n = 1;
    if (total > (24u << 20) || memcmp(t, BOOTMODS_MAGIC, 8) || get_le32(t + 12) != total) return 0;
    uint32_t c = get_le32(t + 8);
    if (c > BOOTMODS_MAX || (uint64_t)c * BOOTMODS_ENT + BOOTMODS_TRAILER > total) return 0;
    *n = c;
    return t - (size_t)c * BOOTMODS_ENT;
}

int bundle_count(void)
{
    uint32_t n;
    return entries(&n) ? (int)n : n ? -EIO : -ENOENT;
}

const void *bundle_entry(uint32_t i, char name[BOOTMODS_NAME], uint32_t *len)
{
    uint32_t n;
    const uint8_t *ent = entries(&n), *x = ent + (size_t)i * BOOTMODS_ENT;
    name[0] = 0;
    if (!ent || i >= n) return 0;
    memcpy(name, x, BOOTMODS_NAME - 1);
    name[BOOTMODS_NAME - 1] = 0;
    uint32_t off = get_le32(x + 24);
    *len = get_le32(x + 28);
    return (uint64_t)off + *len <= (uint64_t)(ent - __bootmods) ? __bootmods + off : 0;
}

int bundle_find(const char *name)
{
    char nm[BOOTMODS_NAME];
    uint32_t len;
    for (int i = 0, n = bundle_count(); i < n; i++) {
        bundle_entry((uint32_t)i, nm, &len);
        if (!strcmp(nm, name)) return i;
    }
    return -1;
}
