/* image.h -- contract: decoded images and the decoders, plus zlib /
 * gzip inflate.
 *
 * Provider: kernel/browser_img*.c, kernel/inflate.c or the
 *           names it picks.
 * Users:    pages, wallpapers, the image viewer,
 *           ui_image drawing, Settings wallpaper previews.
 *
 * PIXELS: 0xAARRGGBB, straight (not premultiplied) alpha, AA = 0xFF opaque.
 * Rows top to bottom, `stride` pixels apart.  px comes from kmalloc; free it
 * with image_free.  (The framebuffer and vga.c use 0x00RRGGBB without
 * alpha; ui.h converts when drawing.)
 *
 * All decoders are pure functions over a buffer (no globals), so they may
 * run on another CPU through task_offload.  Corrupt or hostile input must
 * never crash, hang or overrun: every length is checked, output is capped at
 * IMAGE_MAX_PIXELS, inflate output at its max_out.
 *
 * STUB for consumers before integration: decode BMP only (24/32-bit), return
 * -EOPNOTSUPP for the rest. */
#ifndef IMAGE_H
#define IMAGE_H
#include <stdint.h>
#include <stddef.h>

#define IMAGE_MAX_PIXELS  (16u * 1024u * 1024u)   /* 64 MiB of pixels */

#define IMAGE_FMT_UNKNOWN 0
#define IMAGE_FMT_PNG     1
#define IMAGE_FMT_JPEG    2
#define IMAGE_FMT_GIF     3
#define IMAGE_FMT_BMP     4

struct image {
    int       w, h;
    int       stride;      /* pixels per row (>= w) */
    uint32_t *px;          /* 0xAARRGGBB, kmalloc'd */
    int       has_alpha;   /* 0 when every pixel is opaque (fast blits) */
};

/* Decode PNG (all colour types and bit depths, Adam7, tRNS), JPEG (baseline
 * and progressive, 4:4:4/4:2:2/4:2:0, greyscale, EXIF orientation ignored),
 * GIF (the first frame, transparency) and BMP (24/32-bit, bottom-up or
 * top-down).  0 and *out filled; -EINVAL corrupt or unknown, -EOPNOTSUPP a
 * variant not handled (e.g. 12-bit JPEG), -EFBIG over IMAGE_MAX_PIXELS,
 * -ENOMEM. */
int  image_decode(const void *data, size_t len, struct image *out);
/* Header only: format and size, no pixels.  0 or -EINVAL. */
int  image_probe(const void *data, size_t len, int *format, int *w, int *h);
/* vfs_read_all + image_decode (files up to 32 MiB). */
int  image_load(const char *path, struct image *out);
void image_free(struct image *img);            /* frees px, zeroes *img */
/* Resample to w x h (box filter when shrinking, bilinear when growing).
 * 0 or -ENOMEM. */
int  image_scale(const struct image *src, int w, int h, struct image *out);

/* ------------------------------------------------------------- inflate
 * Decompress a zlib (RFC 1950), gzip (RFC 1952, concatenated members
 * allowed) or raw deflate (RFC 1951) stream.  *out is kmalloc'd (caller
 * kmfree's it), *out_len its size.  Returns 0, -EINVAL (corrupt or bad
 * checksum), -EFBIG (would exceed max_out), -ENOMEM. */
int inflate_zlib(const void *in, size_t in_len, void **out, size_t *out_len, size_t max_out);
int inflate_gzip(const void *in, size_t in_len, void **out, size_t *out_len, size_t max_out);
int inflate_raw(const void *in, size_t in_len, void **out, size_t *out_len, size_t max_out);
/* one gzip member; *used = its bytes in the input (Alpine packages) */
int inflate_gzip_one(const void *in, size_t in_len, void **out, size_t *out_len, size_t max_out, size_t *used);
uint32_t crc32_update(uint32_t crc, const void *data, size_t n);   /* gzip / PNG CRC-32; start with 0 */
uint32_t adler32_update(uint32_t adler, const void *data, size_t n); /* start with 1 */

#endif /* IMAGE_H */
