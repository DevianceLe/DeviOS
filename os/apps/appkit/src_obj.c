/* src_obj.c -- are two objects the same but for the compiler's note of the structs' forms (src.h, obj_same)?
 *
 * DeviOS's compiler writes `.note.dvlayout` into every object: the size and a hash of EVERY complete struct the file saw, used or not, for the
 * live patcher (user/build/dvpatch.c).  So a field added to a struct in a header made every object that includes the header "another one", also
 * where not one instruction or byte of data changed. The kit then took the core and an add-on for "both read the header and
 * both change", asked for a new KABI_EPOCH, and the new core refused the NVIDIA card's driver.
 * Here every section must be the same, byte for byte and with the same header (its place in the file aside), and only that note may differ. */
#include "src.h"

#define SHT_NOBITS_ 8
static uint64_t g64(const uint8_t *p) { uint64_t v = 0; for (int i = 7; i >= 0; i--) v = v << 8 | p[i]; return v; }
static uint32_t g32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint32_t g16(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8; }

struct eobj { const uint8_t *d; size_t n; uint64_t shoff; uint32_t shnum, shstr; };
static int eobj_open(struct eobj *e, const void *d, size_t n)
{
    e->d = d; e->n = n;
    if (n < 64 || memcmp(d, "\177ELF\2\1", 6)) return -1;   /* ELF64, little endian */
    e->shoff = g64(e->d + 0x28);
    e->shnum = g16(e->d + 0x3C);
    e->shstr = g16(e->d + 0x3E);
    if (g16(e->d + 0x3A) != 64 || !e->shnum || e->shstr >= e->shnum || e->shoff > n || (uint64_t)e->shnum * 64 > n - e->shoff) return -1;
    return 0;
}
static const uint8_t *eobj_sh(const struct eobj *e, uint32_t i) { return e->d + e->shoff + (uint64_t)i * 64; }
static const uint8_t *eobj_data(const struct eobj *e, uint32_t i, uint64_t *len)    /* 0: it does not lie in the file */
{
    const uint8_t *h = eobj_sh(e, i);
    uint64_t off = g64(h + 24), sz = g64(h + 32);
    *len = sz;
    if (g32(h + 4) == SHT_NOBITS_) { *len = 0; return e->d; }
    if (off > e->n || sz > e->n - off) return 0;
    return e->d + off;
}
static int eobj_is(const struct eobj *e, uint32_t i, const char *name)
{
    uint64_t l, k = g32(eobj_sh(e, i));
    const uint8_t *s = eobj_data(e, e->shstr, &l);
    size_t m = strlen(name);
    return s && k < l && l - k > m && !memcmp(s + k, name, m) && !s[k + m];
}

/* 1: the same object, or the same but for .note.dvlayout; 0: another one, or not an object this understands */
int obj_same(const void *a, size_t n, const void *b, size_t m)
{
    struct eobj x, y;
    if (n == m && !memcmp(a, b, n)) return 1;
    if (eobj_open(&x, a, n) || eobj_open(&y, b, m) || x.shnum != y.shnum || x.shstr != y.shstr) return 0;
    if (memcmp(x.d, y.d, 0x28) || memcmp(x.d + 0x30, y.d + 0x30, 0x10)) return 0;          /* the header, but where the sections' list lies */
    for (uint32_t i = 0; i < x.shnum; i++) {
        const uint8_t *h = eobj_sh(&x, i), *k = eobj_sh(&y, i);
        int note = eobj_is(&x, i, ".note.dvlayout") && eobj_is(&y, i, ".note.dvlayout");
        if (memcmp(h, k, 24) || memcmp(h + 40, k + 40, 24)) return 0;                     /* name, type, flags, address; link, info, alignment, size of an entry */
        if (note) continue;
        uint64_t la, lb;
        const uint8_t *p = eobj_data(&x, i, &la), *q = eobj_data(&y, i, &lb);
        if (!p || !q || la != lb || g64(h + 32) != g64(k + 32) || memcmp(p, q, (size_t)la)) return 0;
    }
    return 1;
}
