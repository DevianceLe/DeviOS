/* img_png.c -- PNG decoder (image.h): every colour type and bit depth,
 * Adam7 interlacing, PLTE and tRNS.  16-bit samples keep their high byte.
 * Ancillary chunks (gamma, colour profiles, text) are ignored, like PIL.
 * Pure: works on the caller's buffer, allocates with kmalloc. */
#include "image.h"
#include "klib.h"

int br_png_decode(const uint8_t *p, size_t len, struct image *out);
int br_png_probe(const uint8_t *p, size_t len, int *w, int *h);

static const uint8_t sig[8] = { 0x89, 'P', 'N', 'G', 13, 10, 26, 10 };

int br_png_probe(const uint8_t *p, size_t len, int *w, int *h)
{
    if (len < 33 || memcmp(p, sig, 8) || memcmp(p + 12, "IHDR", 4)) return -EINVAL;
    uint32_t ww = get_be32(p + 16), hh = get_be32(p + 20);
    if (!ww || !hh || ww > 0x7FFFFFFF || hh > 0x7FFFFFFF) return -EINVAL;
    *w = (int)ww;
    *h = (int)hh;
    return 0;
}

static inline int paeth(int a, int b, int c)
{
    int p = a + b - c, pa = p > a ? p - a : a - p, pb = p > b ? p - b : b - p, pc = p > c ? p - c : c - p;
    if (pa <= pb && pa <= pc) return a;
    return pb <= pc ? b : c;
}

/* undo the filters of h rows of rb bytes (each preceded by its filter byte) */
static int unfilter(uint8_t *raw, int h, size_t rb, int bpp)
{
    uint8_t *prev = 0;
    for (int y = 0; y < h; y++) {
        uint8_t *row = raw + (size_t)y * (rb + 1);
        int f = row[0];
        uint8_t *r = row + 1;
        size_t i;
        switch (f) {
        case 0: break;
        case 1:
            for (i = (size_t)bpp; i < rb; i++) r[i] = (uint8_t)(r[i] + r[i - bpp]);
            break;
        case 2:
            if (prev) for (i = 0; i < rb; i++) r[i] = (uint8_t)(r[i] + prev[i]);
            break;
        case 3:
            for (i = 0; i < rb; i++) {
                int a = i >= (size_t)bpp ? r[i - bpp] : 0, b = prev ? prev[i] : 0;
                r[i] = (uint8_t)(r[i] + ((a + b) >> 1));
            }
            break;
        case 4:
            for (i = 0; i < rb; i++) {
                int a = i >= (size_t)bpp ? r[i - bpp] : 0, b = prev ? prev[i] : 0;
                int c = prev && i >= (size_t)bpp ? prev[i - bpp] : 0;
                r[i] = (uint8_t)(r[i] + paeth(a, b, c));
            }
            break;
        default:
            return -EINVAL;
        }
        prev = r;
    }
    return 0;
}

struct pinfo {
    int w, h, depth, ctype, channels;
    uint32_t pal[256];       /* ARGB */
    int npal;
    int trns;                /* type 0/2 transparent key present */
    uint16_t key[3];
    int alpha_seen;
};

/* convert one unfiltered row of n pixels to ARGB, writing pixel i to dst[i * step] */
static void row_to_argb(struct pinfo *pi, const uint8_t *r, int n, uint32_t *dst, int step)
{
    int d = pi->depth;
    for (int i = 0; i < n; i++, dst += step) {
        uint32_t px;
        if (pi->ctype == 3 || (pi->ctype == 0 && d < 8)) {
            int v;
            if (d == 8) v = r[i];
            else {
                int per = 8 / d, sh = 8 - d - (i % per) * d;
                v = (r[i / per] >> sh) & ((1 << d) - 1);
            }
            if (pi->ctype == 3) {
                px = v < pi->npal ? pi->pal[v] : 0xFF000000u;
            } else {
                int g = d == 1 ? v * 255 : d == 2 ? v * 85 : v * 17;
                px = 0xFF000000u | (uint32_t)g << 16 | (uint32_t)g << 8 | (uint32_t)g;
                if (pi->trns && v == pi->key[0]) px &= 0x00FFFFFFu;
            }
        } else if (d == 8) {
            const uint8_t *s = r + (size_t)i * pi->channels;
            switch (pi->ctype) {
            case 0:
                px = 0xFF000000u | (uint32_t)s[0] << 16 | (uint32_t)s[0] << 8 | s[0];
                if (pi->trns && s[0] == pi->key[0]) px &= 0x00FFFFFFu;
                break;
            case 2:
                px = 0xFF000000u | (uint32_t)s[0] << 16 | (uint32_t)s[1] << 8 | s[2];
                if (pi->trns && s[0] == pi->key[0] && s[1] == pi->key[1] && s[2] == pi->key[2])
                    px &= 0x00FFFFFFu;
                break;
            case 4:
                px = (uint32_t)s[1] << 24 | (uint32_t)s[0] << 16 | (uint32_t)s[0] << 8 | s[0];
                break;
            default:
                px = (uint32_t)s[3] << 24 | (uint32_t)s[0] << 16 | (uint32_t)s[1] << 8 | s[2];
                break;
            }
        } else {                                 /* 16 bits per sample */
            const uint8_t *s = r + (size_t)i * pi->channels * 2;
            switch (pi->ctype) {
            case 0:
                px = 0xFF000000u | (uint32_t)s[0] << 16 | (uint32_t)s[0] << 8 | s[0];
                if (pi->trns && get_be16(s) == pi->key[0]) px &= 0x00FFFFFFu;
                break;
            case 2:
                px = 0xFF000000u | (uint32_t)s[0] << 16 | (uint32_t)s[2] << 8 | s[4];
                if (pi->trns && get_be16(s) == pi->key[0] && get_be16(s + 2) == pi->key[1] &&
                    get_be16(s + 4) == pi->key[2])
                    px &= 0x00FFFFFFu;
                break;
            case 4:
                px = (uint32_t)s[2] << 24 | (uint32_t)s[0] << 16 | (uint32_t)s[0] << 8 | s[0];
                break;
            default:
                px = (uint32_t)s[6] << 24 | (uint32_t)s[0] << 16 | (uint32_t)s[2] << 8 | s[4];
                break;
            }
        }
        if ((px >> 24) != 0xFF) pi->alpha_seen = 1;
        *dst = px;
    }
}

static size_t rowbytes(const struct pinfo *pi, int w)
{
    return ((size_t)w * (size_t)pi->channels * (size_t)pi->depth + 7) / 8;
}

int br_png_decode(const uint8_t *p, size_t len, struct image *out)
{
    struct pinfo *pi;
    int w, h, e, interlace;
    size_t pos = 8, idat_total = 0;
    uint8_t *idat = 0, *raw = 0;
    uint32_t *px = 0;

    memset(out, 0, sizeof *out);
    if ((e = br_png_probe(p, len, &w, &h))) return e;
    if (get_be32(p + 8) != 13) return -EINVAL;
    pi = kzalloc(sizeof *pi);
    if (!pi) return -ENOMEM;
    pi->w = w;
    pi->h = h;
    pi->depth = p[24];
    pi->ctype = p[25];
    interlace = p[28];
    e = -EINVAL;
    if (p[26] || p[27] || interlace > 1) goto fail;
    switch (pi->ctype) {
    case 0: pi->channels = 1; if (pi->depth != 1 && pi->depth != 2 && pi->depth != 4 && pi->depth != 8 && pi->depth != 16) goto fail; break;
    case 2: pi->channels = 3; if (pi->depth != 8 && pi->depth != 16) goto fail; break;
    case 3: pi->channels = 1; if (pi->depth != 1 && pi->depth != 2 && pi->depth != 4 && pi->depth != 8) goto fail; break;
    case 4: pi->channels = 2; if (pi->depth != 8 && pi->depth != 16) goto fail; break;
    case 6: pi->channels = 4; if (pi->depth != 8 && pi->depth != 16) goto fail; break;
    default: goto fail;
    }
    if ((uint64_t)w * (uint64_t)h > IMAGE_MAX_PIXELS) { e = -EFBIG; goto fail; }

    /* pass 1: walk the chunks, read PLTE/tRNS, size the IDAT data */
    for (int pass = 0; pass < 2; pass++) {
        size_t at = 0;
        int seen_iend = 0, seen_idat = 0;
        pos = 8;
        while (pos + 12 <= len) {
            uint32_t clen = get_be32(p + pos);
            const uint8_t *type = p + pos + 4, *data = p + pos + 8;
            if (clen > len - pos - 12) goto fail;
            if (pass == 0 && crc32_update(0, type, clen + 4) != get_be32(data + clen)) goto fail;
            if (!memcmp(type, "IDAT", 4)) {
                seen_idat = 1;
                if (pass == 0) idat_total += clen;
                else { memcpy(idat + at, data, clen); at += clen; }
            } else if (pass == 1) {
                /* nothing */
            } else if (!memcmp(type, "PLTE", 4)) {
                if (clen % 3 || clen > 768 || seen_idat) goto fail;
                pi->npal = (int)(clen / 3);
                for (int i = 0; i < pi->npal; i++)
                    pi->pal[i] = 0xFF000000u | (uint32_t)data[i * 3] << 16 | (uint32_t)data[i * 3 + 1] << 8 | data[i * 3 + 2];
            } else if (!memcmp(type, "tRNS", 4)) {
                if (pi->ctype == 3) {
                    for (uint32_t i = 0; i < clen && i < 256; i++)
                        pi->pal[i] = (pi->pal[i] & 0x00FFFFFFu) | (uint32_t)data[i] << 24;
                } else if (pi->ctype == 0 && clen >= 2) {
                    pi->trns = 1;
                    pi->key[0] = get_be16(data);
                } else if (pi->ctype == 2 && clen >= 6) {
                    pi->trns = 1;
                    pi->key[0] = get_be16(data);
                    pi->key[1] = get_be16(data + 2);
                    pi->key[2] = get_be16(data + 4);
                }
            } else if (!memcmp(type, "IEND", 4)) {
                seen_iend = 1;
            } else if (!(type[0] & 0x20) && memcmp(type, "IHDR", 4)) {
                goto fail;                         /* an unknown critical chunk */
            }
            pos += 12 + clen;
            if (seen_iend) break;
        }
        if (pass == 0) {
            if (!idat_total || (pi->ctype == 3 && !pi->npal)) goto fail;
            idat = kmalloc(idat_total);
            if (!idat) { e = -ENOMEM; goto fail; }
        }
    }
    /* the 8-bit tRNS key for low-depth grey compares the raw sample */

    /* the size of the filtered data */
    static const int ax[7] = { 0, 4, 0, 2, 0, 1, 0 }, ay[7] = { 0, 0, 4, 0, 2, 0, 1 };
    static const int dx[7] = { 8, 8, 4, 4, 2, 2, 1 }, dy[7] = { 8, 8, 8, 4, 4, 2, 2 };
    size_t need = 0;
    if (!interlace) need = (size_t)h * (rowbytes(pi, w) + 1);
    else
        for (int k = 0; k < 7; k++) {
            int pw = (w - ax[k] + dx[k] - 1) / dx[k], ph = (h - ay[k] + dy[k] - 1) / dy[k];
            if (pw > 0 && ph > 0) need += (size_t)ph * (rowbytes(pi, pw) + 1);
        }
    size_t got;
    e = inflate_zlib(idat, idat_total, (void **)&raw, &got, need);
    kmfree(idat);
    idat = 0;
    if (e == -EFBIG) e = -EINVAL;               /* more data than the image holds */
    if (e) goto fail;
    if (got < need) { e = -EINVAL; goto fail; }

    px = kmalloc((size_t)w * (size_t)h * 4);
    if (!px) { e = -ENOMEM; goto fail; }
    int bpp = (pi->channels * pi->depth + 7) / 8;
    if (!interlace) {
        size_t rb = rowbytes(pi, w);
        if ((e = unfilter(raw, h, rb, bpp))) goto fail;
        for (int y = 0; y < h; y++)
            row_to_argb(pi, raw + (size_t)y * (rb + 1) + 1, w, px + (size_t)y * w, 1);
    } else {
        uint8_t *q = raw;
        for (int k = 0; k < 7; k++) {
            int pw = (w - ax[k] + dx[k] - 1) / dx[k], ph = (h - ay[k] + dy[k] - 1) / dy[k];
            if (pw <= 0 || ph <= 0) continue;
            size_t rb = rowbytes(pi, pw);
            if ((e = unfilter(q, ph, rb, bpp))) goto fail;
            for (int j = 0; j < ph; j++)
                row_to_argb(pi, q + (size_t)j * (rb + 1) + 1, pw,
                            px + (size_t)(ay[k] + j * dy[k]) * w + ax[k], dx[k]);
            q += (size_t)ph * (rb + 1);
        }
    }
    kmfree(raw);
    out->w = w;
    out->h = h;
    out->stride = w;
    out->px = px;
    out->has_alpha = pi->alpha_seen;
    kmfree(pi);
    return 0;
fail:
    kmfree(idat);
    kmfree(raw);
    kmfree(px);
    kmfree(pi);
    return e;
}
