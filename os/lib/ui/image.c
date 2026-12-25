/* image.c -- image.h's front door: format sniffing, image_decode/probe/load/
 * free and image_scale (box filter when shrinking, bilinear when growing,
 * one axis at a time, on premultiplied alpha). */
#include "image.h"
#include "klib.h"
#include "vfs.h"

int br_png_decode(const uint8_t *p, size_t len, struct image *out);
int br_png_probe(const uint8_t *p, size_t len, int *w, int *h);
int br_jpeg_decode(const uint8_t *p, size_t len, struct image *out);
int br_jpeg_probe(const uint8_t *p, size_t len, int *w, int *h);
int br_gif_decode(const uint8_t *p, size_t len, struct image *out);
int br_gif_probe(const uint8_t *p, size_t len, int *w, int *h);
int br_bmp_decode(const uint8_t *p, size_t len, struct image *out);
int br_bmp_probe(const uint8_t *p, size_t len, int *w, int *h);
int br_image_format(const void *data, size_t len);

int br_image_format(const void *data, size_t len)
{
    const uint8_t *p = data;
    if (len >= 8 && p[0] == 0x89 && p[1] == 'P' && p[2] == 'N' && p[3] == 'G') return IMAGE_FMT_PNG;
    if (len >= 3 && p[0] == 0xFF && p[1] == 0xD8 && p[2] == 0xFF) return IMAGE_FMT_JPEG;
    if (len >= 6 && !memcmp(p, "GIF8", 4)) return IMAGE_FMT_GIF;
    if (len >= 2 && p[0] == 'B' && p[1] == 'M') return IMAGE_FMT_BMP;
    return IMAGE_FMT_UNKNOWN;
}

int image_probe(const void *data, size_t len, int *format, int *w, int *h)
{
    int f = br_image_format(data, len), e = -EINVAL, ww = 0, hh = 0;
    switch (f) {
    case IMAGE_FMT_PNG: e = br_png_probe(data, len, &ww, &hh); break;
    case IMAGE_FMT_JPEG: e = br_jpeg_probe(data, len, &ww, &hh); break;
    case IMAGE_FMT_GIF: e = br_gif_probe(data, len, &ww, &hh); break;
    case IMAGE_FMT_BMP: e = br_bmp_probe(data, len, &ww, &hh); break;
    }
    if (e) return -EINVAL;
    if (format) *format = f;
    if (w) *w = ww;
    if (h) *h = hh;
    return 0;
}

int image_decode(const void *data, size_t len, struct image *out)
{
    memset(out, 0, sizeof *out);
    if (!data) return -EINVAL;
    switch (br_image_format(data, len)) {
    case IMAGE_FMT_PNG: return br_png_decode(data, len, out);
    case IMAGE_FMT_JPEG: return br_jpeg_decode(data, len, out);
    case IMAGE_FMT_GIF: return br_gif_decode(data, len, out);
    case IMAGE_FMT_BMP: return br_bmp_decode(data, len, out);
    }
    return -EINVAL;
}

int image_load(const char *path, struct image *out)
{
    void *data;
    size_t len;
    memset(out, 0, sizeof *out);
    int e = vfs_read_all(path, &data, &len, 32u << 20);
    if (e < 0) return e;
    e = image_decode(data, len, out);
    kmfree(data);
    return e;
}

void image_free(struct image *img)
{
    if (!img) return;
    kmfree(img->px);
    memset(img, 0, sizeof *img);
}

/* ----------------------------------------------------------------- scaling
 * Pixels are carried premultiplied, 16 bits per channel (value * 257), in
 * uint64 words (a r g b, 16 bits each), so filtering never bleeds the colour
 * of transparent pixels. */
static inline uint64_t premul(uint32_t c)
{
    uint64_t a = c >> 24, r = (c >> 16) & 255, g = (c >> 8) & 255, b = c & 255;
    r = r * a * 257 / 255;
    g = g * a * 257 / 255;
    b = b * a * 257 / 255;
    return (a * 257) << 48 | r << 32 | g << 16 | b;
}

static inline uint32_t unpremul(uint64_t v)
{
    uint32_t a = (uint32_t)(v >> 48), r = (uint32_t)(v >> 32) & 0xFFFF, g = (uint32_t)(v >> 16) & 0xFFFF,
             b = (uint32_t)v & 0xFFFF;
    if (!a) return 0;
    r = (r * 255 + a / 2) / a;
    g = (g * 255 + a / 2) / a;
    b = (b * 255 + a / 2) / a;
    if (r > 255) r = 255;
    if (g > 255) g = 255;
    if (b > 255) b = 255;
    return (uint32_t)((a + 128) / 257) << 24 | r << 16 | g << 8 | b;
}

/* resample n source samples (src[i * sstep]) into m (dst[j * dstep]) */
static void resample(const uint64_t *src, int n, long sstep, uint64_t *dst, int m, long dstep)
{
    if (m == n) {
        for (int j = 0; j < m; j++) dst[j * dstep] = src[j * sstep];
        return;
    }
    if (m < n) {
        /* box: dest j covers source [j*n/m, (j+1)*n/m) in 1/m units */
        for (int j = 0; j < m; j++) {
            uint64_t s0 = (uint64_t)j * n, s1 = (uint64_t)(j + 1) * n;   /* in units of 1/m */
            uint64_t acc[4] = { 0, 0, 0, 0 };
            for (uint64_t pos = s0; pos < s1; ) {
                uint64_t i = pos / m, end = (i + 1) * m;
                if (end > s1) end = s1;
                uint64_t wgt = end - pos, v = src[(long)i * sstep];
                acc[0] += (v >> 48) * wgt;
                acc[1] += ((v >> 32) & 0xFFFF) * wgt;
                acc[2] += ((v >> 16) & 0xFFFF) * wgt;
                acc[3] += (v & 0xFFFF) * wgt;
                pos = end;
            }
            uint64_t d = (uint64_t)n, h = d / 2;
            dst[j * dstep] = ((acc[0] + h) / d) << 48 | ((acc[1] + h) / d) << 32 |
                             ((acc[2] + h) / d) << 16 | ((acc[3] + h) / d);
        }
        return;
    }
    /* bilinear, sample centres aligned */
    for (int j = 0; j < m; j++) {
        long fx = ((long)(2 * j + 1) * n * 256) / (2 * m) - 128;   /* source position * 256 */
        if (fx < 0) fx = 0;
        long i = fx >> 8, f = fx & 255;
        if (i >= n - 1) { i = n - 1; f = 0; }
        uint64_t a = src[i * sstep], b = src[(i + (f ? 1 : 0)) * sstep], o = 0;
        for (int k = 0; k < 64; k += 16) {
            uint64_t ca = (a >> k) & 0xFFFF, cb = (b >> k) & 0xFFFF;
            o |= ((ca * (uint64_t)(256 - f) + cb * (uint64_t)f + 128) >> 8) << k;
        }
        dst[j * dstep] = o;
    }
}

int image_scale(const struct image *src, int w, int h, struct image *out)
{
    memset(out, 0, sizeof *out);
    if (!src || !src->px || src->w <= 0 || src->h <= 0 || w <= 0 || h <= 0) return -EINVAL;
    if ((uint64_t)w * h > IMAGE_MAX_PIXELS) return -EFBIG;
    int sw = src->w, sh = src->h;
    uint64_t *row = kmalloc((size_t)sw * 8), *b = kmalloc((size_t)w * sh * 8), *col = kmalloc((size_t)h * 8);
    uint32_t *px = kmalloc((size_t)w * h * 4);
    if (!row || !b || !col || !px) { kmfree(row); kmfree(b); kmfree(col); kmfree(px); return -ENOMEM; }
    for (int y = 0; y < sh; y++) {
        const uint32_t *s = src->px + (size_t)y * src->stride;
        for (int x = 0; x < sw; x++) row[x] = premul(s[x]);
        resample(row, sw, 1, b + (size_t)y * w, w, 1);
    }
    int alpha = 0;
    for (int x = 0; x < w; x++) {
        resample(b + x, sh, w, col, h, 1);
        for (int y = 0; y < h; y++) {
            uint32_t c = unpremul(col[y]);
            px[(size_t)y * w + x] = c;
            if ((c >> 24) != 255) alpha = 1;
        }
    }
    kmfree(row);
    kmfree(b);
    kmfree(col);
    out->w = w;
    out->h = h;
    out->stride = w;
    out->px = px;
    out->has_alpha = alpha;
    return 0;
}
