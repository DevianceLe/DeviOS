/* app_png.c -- a picture as a PNG: the icons, the pictures of appkit look, app_save_picture.
 * One deflate block with the fixed codes, and only two places looked at for the same bytes: the pixel before and the
 * row above.  A window (flat areas, some text) becomes a twentieth to a fiftieth of its pixels in a few milliseconds. */
#include "ui.h"
#include "image.h"
#include "klib.h"

struct bits { uint8_t *o; size_t n; uint64_t acc; int have; };
static void put(struct bits *b, uint32_t v, int n)       /* the lowest bit first */
{
    b->acc |= (uint64_t)v << b->have;
    b->have += n;
    while (b->have >= 8) { b->o[b->n++] = (uint8_t)b->acc; b->acc >>= 8; b->have -= 8; }
}
static uint32_t turned(uint32_t v, int n) { uint32_t r = 0; while (n--) { r = r << 1 | (v & 1); v >>= 1; } return r; }
static uint16_t lit[288];
static uint8_t litn[288];

static void symbol(struct bits *b, int s) { put(b, lit[s], litn[s]); }
static void codes(void)
{
    for (int i = 0; i < 288; i++) {
        int n = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
        int v = i < 144 ? 0x30 + i : i < 256 ? 0x190 + i - 144 : i < 280 ? i - 256 : 0xC0 + i - 280;
        lit[i] = (uint16_t)turned((uint32_t)v, n);
        litn[i] = (uint8_t)n;
    }
}
static void match(struct bits *b, int len, int dist)
{
    int s = 0, e = 0, base = 3;
    if (len == 258) symbol(b, 285);
    else {
        while (len >= base + (1 << e)) { base += 1 << e; s++; e = s < 8 ? 0 : (s - 4) / 4; }
        symbol(b, 257 + s);
        put(b, (uint32_t)(len - base), e);
    }
    s = e = 0;
    base = 1;
    while (dist >= base + (1 << e)) { base += 1 << e; s++; e = s < 4 ? 0 : (s - 2) / 2; }
    put(b, turned((uint32_t)s, 5), 5);
    put(b, (uint32_t)(dist - base), e);
}

static size_t chunk(uint8_t *o, const char *type, const uint8_t *d, size_t n)
{
    put_be32(o, (uint32_t)n);
    memcpy(o + 4, type, 4);
    if (n && d) memcpy(o + 8, d, n);
    put_be32(o + 8 + n, crc32_update(0, o + 4, n + 4));
    return n + 12;
}

/* the file, kmalloc'd (0: no memory); alpha: with transparency */
uint8_t *app_kit_png(const uint32_t *px, int stride, int w, int h, int alpha, size_t *len)
{
    size_t bpp = alpha ? 4 : 3, row = (size_t)w * bpp + 1, raw = row * (size_t)h, i = 0;
    uint8_t *r = kmalloc(raw + 1), *o = kmalloc(raw + raw / 8 + 200), head[13];
    struct bits b;
    if (!r || !o || w < 1 || h < 1) { kmfree(r); kmfree(o); return 0; }
    for (int y = 0; y < h; y++) {
        const uint32_t *s = px + (size_t)y * (size_t)stride;
        uint8_t *q = r + row * (size_t)y;
        *q++ = 0;
        for (int x = 0; x < w; x++, q += bpp) {
            q[0] = (uint8_t)(s[x] >> 16);
            q[1] = (uint8_t)(s[x] >> 8);
            q[2] = (uint8_t)s[x];
            if (alpha) q[3] = (uint8_t)(s[x] >> 24);
        }
    }
    memcpy(o, "\211PNG\r\n\032\n", 8);
    put_be32(head, (uint32_t)w);
    put_be32(head + 4, (uint32_t)h);
    head[8] = 8;
    head[9] = alpha ? 6 : 2;
    head[10] = head[11] = head[12] = 0;
    size_t l = 8 + chunk(o + 8, "IHDR", head, 13);
    if (!litn[0]) codes();
    memset(&b, 0, sizeof b);
    b.o = o + l + 8;
    b.o[b.n++] = 0x78;
    b.o[b.n++] = 1;
    put(&b, 3, 3);                                       /* the last block, fixed codes */
    while (i < raw) {
        size_t left = raw - i, best = 0, dist = 0, max = left < 258 ? left : 258, k;
        if (i >= bpp) { for (k = 0; k < max && r[i + k] == r[i + k - bpp]; k++); if (k > 3) { best = k; dist = bpp; } }
        if (i >= row && row <= 32768 && best < max) { for (k = 0; k < max && r[i + k] == r[i + k - row]; k++); if (k > 3 && k > best) { best = k; dist = row; } }
        if (best) { match(&b, (int)best, (int)dist); i += best; }
        else symbol(&b, r[i++]);
    }
    symbol(&b, 256);
    put(&b, 0, 7);                                       /* the last byte is full */
    put_be32(b.o + b.n, adler32_update(1, r, raw));
    l += chunk(o + l, "IDAT", 0, b.n + 4);
    l += chunk(o + l, "IEND", 0, 0);
    kmfree(r);
    *len = l;
    return o;
}
