/* img_bmp.c -- BMP decoder (image.h): 1/4/8-bit palettes, 16-bit (5:5:5 or
 * bit fields), 24-bit, 32-bit (alpha only with an alpha bit-field mask, like
 * PIL: a plain BI_RGB 32-bit file is opaque), bottom-up or top-down,
 * BITMAPCOREHEADER and the 40..124-byte info headers.  RLE files give
 * -EOPNOTSUPP.  Pure. */
#include "image.h"
#include "klib.h"

int br_bmp_decode(const uint8_t *p, size_t len, struct image *out);
int br_bmp_probe(const uint8_t *p, size_t len, int *w, int *h);

int br_bmp_probe(const uint8_t *p, size_t len, int *w, int *h)
{
    if (len < 26 || p[0] != 'B' || p[1] != 'M') return -EINVAL;
    uint32_t hs = get_le32(p + 14);
    long ww, hh;
    if (hs == 12) { ww = get_le16(p + 18); hh = get_le16(p + 20); }
    else if (hs >= 40 && len >= 26) { ww = (int32_t)get_le32(p + 18); hh = (int32_t)get_le32(p + 22); }
    else return -EINVAL;
    if (hh < 0) hh = -hh;
    if (ww <= 0 || hh <= 0 || ww > 0x7FFFFFFF || hh > 0x7FFFFFFF) return -EINVAL;
    *w = (int)ww;
    *h = (int)hh;
    return 0;
}

/* value of a masked field scaled to 8 bits */
static int field(uint32_t v, uint32_t m)
{
    if (!m) return -1;
    int sh = 0, bits = 0;
    while (!(m & 1)) { m >>= 1; sh++; }
    while (m & 1) { m >>= 1; bits++; }
    uint32_t x = (v >> sh) & ((1u << bits) - 1);
    if (bits >= 8) return (int)(x >> (bits - 8));
    return (int)((x * 255 + ((1u << bits) - 1) / 2) / ((1u << bits) - 1));
}

int br_bmp_decode(const uint8_t *p, size_t len, struct image *out)
{
    int w, h, e;
    memset(out, 0, sizeof *out);
    if ((e = br_bmp_probe(p, len, &w, &h))) return e;
    if ((uint64_t)w * h > IMAGE_MAX_PIXELS) return -EFBIG;
    uint32_t off = get_le32(p + 10), hs = get_le32(p + 14);
    int topdown = 0, bpp, comp = 0, ncol = 0, psize = 4;
    uint32_t rm = 0, gm = 0, bm = 0, am = 0;
    if (hs == 12) {
        bpp = get_le16(p + 24);
        psize = 3;
    } else {
        if (len < 14 + 40) return -EINVAL;
        topdown = (int32_t)get_le32(p + 22) < 0;
        bpp = get_le16(p + 28);
        comp = (int)get_le32(p + 30);
        ncol = (int)get_le32(p + 46);
        if (comp == 3 || comp == 6) {
            /* masks follow a 40-byte header, or sit inside a bigger one */
            if (14 + 40 + 12 > len) return -EINVAL;
            rm = get_le32(p + 54);
            gm = get_le32(p + 58);
            bm = get_le32(p + 62);
            if (comp == 6 || hs >= 56) { if (14 + 40 + 16 > len) return -EINVAL; am = get_le32(p + 66); }
        } else if (comp == 1 || comp == 2) return -EOPNOTSUPP;
        else if (comp != 0) return -EOPNOTSUPP;
    }
    if (bpp != 1 && bpp != 4 && bpp != 8 && bpp != 16 && bpp != 24 && bpp != 32) return -EOPNOTSUPP;
    if ((comp == 3 || comp == 6) && bpp != 16 && bpp != 32) return -EINVAL;
    uint32_t pal[256];
    int npal = 0;
    if (bpp <= 8) {
        npal = ncol > 0 && ncol <= (1 << bpp) ? ncol : 1 << bpp;
        size_t ps = 14 + hs;
        if (ps + (size_t)npal * psize > len) npal = (int)((len - ps) / psize);
        for (int i = 0; i < npal; i++) {
            const uint8_t *c = p + ps + (size_t)i * psize;
            pal[i] = 0xFF000000u | (uint32_t)c[2] << 16 | (uint32_t)c[1] << 8 | c[0];
        }
    }
    if (bpp == 16 && comp == 0) { rm = 0x7C00; gm = 0x03E0; bm = 0x001F; }
    size_t stride = (((size_t)w * bpp + 31) / 32) * 4;
    if (off > len || stride * (size_t)h > len - off) return -EINVAL;
    uint32_t *px = kmalloc((size_t)w * h * 4);
    if (!px) return -ENOMEM;
    int has_alpha = 0;
    for (int y = 0; y < h; y++) {
        const uint8_t *r = p + off + (size_t)(topdown ? y : h - 1 - y) * stride;
        uint32_t *o = px + (size_t)y * w;
        for (int x = 0; x < w; x++) {
            uint32_t c;
            if (bpp <= 8) {
                int per = 8 / bpp, idx;
                if (bpp == 8) idx = r[x];
                else idx = (r[x / per] >> (8 - bpp - (x % per) * bpp)) & ((1 << bpp) - 1);
                c = idx < npal ? pal[idx] : 0xFF000000u;
            } else if (bpp == 24) {
                const uint8_t *s = r + x * 3;
                c = 0xFF000000u | (uint32_t)s[2] << 16 | (uint32_t)s[1] << 8 | s[0];
            } else {
                uint32_t v = bpp == 16 ? get_le16(r + x * 2) : get_le32(r + x * 4);
                if (bpp == 32 && !rm && !gm && !bm) { rm = 0xFF0000; gm = 0xFF00; bm = 0xFF; }
                int R = field(v, rm), G = field(v, gm), B = field(v, bm), A = field(v, am);
                if (R < 0) R = 0;
                if (G < 0) G = 0;
                if (B < 0) B = 0;
                if (A < 0) A = 255;
                c = (uint32_t)A << 24 | (uint32_t)R << 16 | (uint32_t)G << 8 | (uint32_t)B;
                if (A != 255) has_alpha = 1;
            }
            o[x] = c;
        }
    }
    out->w = w;
    out->h = h;
    out->stride = w;
    out->px = px;
    out->has_alpha = has_alpha;
    return 0;
}
