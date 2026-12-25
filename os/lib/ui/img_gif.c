/* img_gif.c -- GIF decoder (image.h): the first frame of a GIF87a/89a,
 * global or local colour table, interlacing, the Graphic Control
 * Extension's transparent index.  The canvas is the logical screen; what the
 * first frame does not cover stays transparent.  Pure. */
#include "image.h"
#include "klib.h"

int br_gif_decode(const uint8_t *p, size_t len, struct image *out);
int br_gif_probe(const uint8_t *p, size_t len, int *w, int *h);

int br_gif_probe(const uint8_t *p, size_t len, int *w, int *h)
{
    if (len < 13 || memcmp(p, "GIF8", 4) || (p[4] != '7' && p[4] != '9') || p[5] != 'a') return -EINVAL;
    *w = get_le16(p + 6);
    *h = get_le16(p + 8);
    return *w && *h ? 0 : -EINVAL;
}

struct lzw {
    uint16_t prefix[4096];
    uint8_t  suffix[4096];
    uint8_t  first[4096];
    uint8_t  stack[4097];
};

int br_gif_decode(const uint8_t *p, size_t len, struct image *out)
{
    int W, H, e;
    uint32_t gpal[256], lpal[256], *pal = gpal;
    int gn = 0, ln = 0, npal = 0, trans = -1;
    size_t pos = 13;
    memset(out, 0, sizeof *out);
    if ((e = br_gif_probe(p, len, &W, &H))) return e;
    if ((uint64_t)W * H > IMAGE_MAX_PIXELS) return -EFBIG;
    if (p[10] & 0x80) {
        gn = 2 << (p[10] & 7);
        if (pos + 3u * gn > len) return -EINVAL;
        for (int i = 0; i < gn; i++)
            gpal[i] = 0xFF000000u | (uint32_t)p[pos + i * 3] << 16 | (uint32_t)p[pos + i * 3 + 1] << 8 | p[pos + i * 3 + 2];
        pos += 3u * gn;
    }
    npal = gn;
    /* find the first image, reading extensions on the way */
    for (;;) {
        if (pos >= len) return -EINVAL;
        int b = p[pos++];
        if (b == 0x2C) break;
        if (b == 0x3B) return -EINVAL;              /* trailer before any image */
        if (b != 0x21 || pos >= len) return -EINVAL;
        int label = p[pos++];
        int first = 1;
        while (pos < len) {
            int n = p[pos++];
            if (!n) break;
            if (pos + (size_t)n > len) return -EINVAL;
            if (label == 0xF9 && first && n >= 4 && (p[pos] & 1)) trans = p[pos + 3];
            first = 0;
            pos += (size_t)n;
        }
    }
    if (pos + 9 > len) return -EINVAL;
    int fx = get_le16(p + pos), fy = get_le16(p + pos + 2);
    int fw = get_le16(p + pos + 4), fh = get_le16(p + pos + 6), flags = p[pos + 8];
    pos += 9;
    if (flags & 0x80) {
        ln = 2 << (flags & 7);
        if (pos + 3u * ln > len) return -EINVAL;
        for (int i = 0; i < ln; i++)
            lpal[i] = 0xFF000000u | (uint32_t)p[pos + i * 3] << 16 | (uint32_t)p[pos + i * 3 + 1] << 8 | p[pos + i * 3 + 2];
        pos += 3u * ln;
        pal = lpal;
        npal = ln;
    }
    int interlace = flags & 0x40;
    if (pos >= len) return -EINVAL;
    int min = p[pos++];
    if (min < 1 || min > 11) return -EINVAL;

    uint32_t *px = kzalloc((size_t)W * H * 4);
    struct lzw *z = kmalloc(sizeof *z);
    if (!px || !z) { kmfree(px); kmfree(z); return -ENOMEM; }

    int clear = 1 << min, eoi = clear + 1, avail = clear + 2, size = min + 1, mask = (1 << size) - 1;
    int old = -1;
    for (int i = 0; i < clear; i++) { z->prefix[i] = 0xFFFF; z->suffix[i] = (uint8_t)i; z->first[i] = (uint8_t)i; }
    uint32_t bits = 0;
    int nbits = 0, blk = 0;
    long npix = (long)fw * fh, done = 0;
    int x = 0, y = 0, pass = 0;
    static const int istart[4] = { 0, 4, 2, 1 }, istep[4] = { 8, 8, 4, 2 };
    int has_alpha = 0, ended = 0;

    while (done < npix && !ended) {
        /* next code */
        while (nbits < size) {
            if (!blk) {
                if (pos >= len) { ended = 1; break; }
                blk = p[pos++];
                if (!blk) { ended = 1; break; }
            }
            if (pos >= len) { ended = 1; break; }
            bits |= (uint32_t)p[pos++] << nbits;
            nbits += 8;
            blk--;
        }
        if (ended) break;
        int code = (int)(bits & (uint32_t)mask);
        bits >>= size;
        nbits -= size;
        if (code == clear) {
            size = min + 1;
            mask = (1 << size) - 1;
            avail = clear + 2;
            old = -1;
            continue;
        }
        if (code == eoi) break;
        int sp = 0, in = code;
        if (old < 0) {
            if (code >= clear) break;               /* corrupt */
            z->stack[sp++] = z->suffix[code];
        } else {
            if (code > avail || (code == avail && avail >= 4096)) break;
            if (code == avail) { z->stack[sp++] = z->first[old]; in = old; }
            while (in >= clear) {
                if (sp >= 4096 || in >= 4096) { ended = 1; break; }
                z->stack[sp++] = z->suffix[in];
                in = z->prefix[in];
            }
            if (ended) break;
            z->stack[sp++] = z->suffix[in];
            if (avail < 4096) {
                z->prefix[avail] = (uint16_t)old;
                z->suffix[avail] = z->suffix[in];   /* the first byte of code's string */
                z->first[avail] = z->first[old];    /* the new string starts like old's */
                avail++;
                if (avail > mask && size < 12) { size++; mask = (1 << size) - 1; }
            }
        }
        old = code;
        /* output the string (stack holds it reversed) */
        while (sp > 0 && done < npix) {
            int idx = z->stack[--sp];
            int cx = fx + x, cy = fy + y;
            if (cx < W && cy < H) {
                uint32_t c = idx < npal ? pal[idx] : 0xFF000000u;
                if (idx == trans) { c &= 0x00FFFFFFu; has_alpha = 1; }
                px[(size_t)cy * W + cx] = c;
            }
            done++;
            if (++x >= fw) {
                x = 0;
                if (!interlace) y++;
                else {
                    y += istep[pass];
                    while (y >= fh && pass < 3) { pass++; y = istart[pass]; }
                }
            }
        }
    }
    kmfree(z);
    if (fx > 0 || fy > 0 || fx + fw < W || fy + fh < H || done < npix) has_alpha = 1;
    out->w = W;
    out->h = H;
    out->stride = W;
    out->px = px;
    out->has_alpha = has_alpha;
    return 0;
}
