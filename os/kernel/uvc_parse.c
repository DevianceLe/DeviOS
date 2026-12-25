/* uvc_parse.c -- the pure parts of the webcam driver (uvc.h): the UVC
 * descriptor parser, the isochronous payload assembler, the MJPEG
 * Huffman-table fix and the frame scalers. */
#ifdef UVC_HOST_TEST
#include <string.h>
#include <errno.h>
#else
#include "klib.h"
#endif
#include "uvc.h"

static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint16_t be16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

/* ------------------------------------------------------------ descriptors */
#define DT_INTERFACE 4
#define DT_ENDPOINT  5
#define CS_INTERFACE 0x24
#define CC_VIDEO     0x0E
#define SC_VC        1
#define SC_VS        2

const char *uvc_kind_name(int kind)
{
    return kind == UVC_KIND_MJPEG ? "MJPEG" : kind == UVC_KIND_YUY2 ? "YUY2" : "?";
}

int uvc_probe_len(uint16_t bcd)
{
    return bcd >= 0x0150 ? 48 : bcd >= 0x0110 ? 34 : 26;
}

static const uint8_t guid_yuy2[16] = { 'Y', 'U', 'Y', '2', 0x00, 0x00, 0x10, 0x00,
                                       0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71 };

int uvc_parse_config(const uint8_t *cfg, size_t len, int vc_want, struct uvc_desc *out)
{
    memset(out, 0, sizeof *out);
    int vc = -1, vs = -1;
    /* pass 1: the VideoControl header names its streaming interfaces */
    int cur = -1, cls = 0, sub = 0;
    size_t i;
    for (i = 0; i + 2 <= len && cfg[i] >= 2 && i + cfg[i] <= len; i += cfg[i]) {
        const uint8_t *p = cfg + i;
        if (p[1] == DT_INTERFACE && p[0] >= 9) { cur = p[2]; cls = p[5]; sub = p[6]; continue; }
        if (p[1] != CS_INTERFACE || cls != CC_VIDEO || sub != SC_VC || p[0] < 12 || p[2] != 1) continue;
        if (vc >= 0 || (vc_want >= 0 && cur != vc_want)) continue;
        if (p[11] < 1 || p[0] < 12 + p[11] - 1 + 1) continue;
        vc = cur;
        vs = p[12];
        out->bcd_uvc = le16(p + 3);
    }
    if (vc < 0 || vs < 0) return -EINVAL;
    out->vc_intf = (uint8_t)vc;
    out->vs_intf = (uint8_t)vs;
    /* pass 2: the streaming interface's formats, frames and alternate settings */
    int alt = 0, kind = 0, fmt = 0, invs = 0;
    for (i = 0; i + 2 <= len && cfg[i] >= 2 && i + cfg[i] <= len; i += cfg[i]) {
        const uint8_t *p = cfg + i;
        if (p[1] == DT_INTERFACE && p[0] >= 9) {
            invs = p[2] == vs && p[5] == CC_VIDEO && p[6] == SC_VS;
            alt = p[3];
            continue;
        }
        if (!invs) continue;
        if (p[1] == DT_ENDPOINT && p[0] >= 7) {
            if (alt == 0 || (p[3] & 3) != 1 || !(p[2] & 0x80) || out->nalts >= UVC_MAX_ALTS) continue;
            struct uvc_alt *a = &out->alts[out->nalts++];
            a->alt = (uint8_t)alt;
            a->ep = p[2];
            a->attr = p[3];
            a->wmax = le16(p + 4);
            a->interval = p[6];
            a->bytes = (uint32_t)(a->wmax & 0x7FF) * (1u + ((a->wmax >> 11) & 3u));
            continue;
        }
        if (p[1] != CS_INTERFACE || alt != 0 || p[0] < 3) continue;
        switch (p[2]) {
        case 0x01:                                  /* VS_INPUT_HEADER */
            if (p[0] >= 13) out->vs_ep = p[6];
            break;
        case 0x06:                                  /* VS_FORMAT_MJPEG */
            if (p[0] < 11) { kind = 0; break; }
            kind = UVC_KIND_MJPEG;
            fmt = p[3];
            out->nformats++;
            break;
        case 0x04:                                  /* VS_FORMAT_UNCOMPRESSED */
            if (p[0] < 27) { kind = 0; break; }
            kind = memcmp(p + 5, guid_yuy2, 16) ? 0 : UVC_KIND_YUY2;
            fmt = p[3];
            if (kind) out->nformats++;
            break;
        case 0x10: case 0x0A: case 0x0C: case 0x12:   /* frame-based, MPEG2-TS, DV, stream-based */
            kind = 0;
            break;
        case 0x05: case 0x07: {                     /* VS_FRAME_UNCOMPRESSED / VS_FRAME_MJPEG */
            if (!kind || p[0] < 26) break;
            if ((p[2] == 0x07) != (kind == UVC_KIND_MJPEG)) break;
            if (out->nframes >= UVC_MAX_FRAMES) break;
            struct uvc_frame *f = &out->frames[out->nframes];
            memset(f, 0, sizeof *f);
            f->fmt_index = (uint8_t)fmt;
            f->frame_index = p[3];
            f->kind = (uint8_t)kind;
            f->w = le16(p + 5);
            f->h = le16(p + 7);
            f->max_size = le32(p + 17);
            f->def_ival = le32(p + 21);
            int t = p[25];
            if (t == 0) {
                if (p[0] < 38) break;
                for (int k = 0; k < 3; k++) f->ival[k] = le32(p + 26 + 4 * k);
            } else {
                int n = 0;
                for (int k = 0; k < t && 26 + 4 * k + 4 <= p[0] && n < UVC_MAX_IVALS; k++)
                    f->ival[n++] = le32(p + 26 + 4 * k);
                f->nival = (uint8_t)n;
            }
            if (!f->w || !f->h) break;
            if (!f->def_ival) f->def_ival = f->nival ? f->ival[0] : f->ival[0] ? f->ival[0] : 333333;
            out->nframes++;
            break;
        }
        default:
            break;
        }
    }
    return out->nframes && out->nalts ? 0 : -EINVAL;
}

int uvc_pick_alt(const struct uvc_desc *d, uint32_t payload)
{
    int best = -1, big = -1;
    for (int i = 0; i < d->nalts; i++) {
        const struct uvc_alt *a = &d->alts[i];
        if (big < 0 || a->bytes > d->alts[big].bytes) big = i;
        if (payload && a->bytes >= payload && (best < 0 || a->bytes < d->alts[best].bytes)) best = i;
    }
    return best >= 0 ? best : big;
}

/* -------------------------------------------------------------- assembler */
void uvc_asm_reset(struct uvc_asm *a)
{
    a->len = 0;
    a->fid = -1;
    a->bad = 0;
}

static void asm_finish(struct uvc_asm *a)
{
    int ok = !a->bad && a->len > 0;
    if (ok && a->kind == UVC_KIND_YUY2 && a->expect && a->len != a->expect) ok = 0;
    if (ok && a->kind == UVC_KIND_MJPEG && (a->len < 4 || a->buf[0] != 0xFF || a->buf[1] != 0xD8)) ok = 0;
    uint32_t n = a->len;
    a->len = 0;
    a->bad = 0;
    if (!ok) { a->frames_bad++; return; }
    a->frames_ok++;
    if (a->done) a->done(a->ctx, n);
}

int uvc_asm_packet(struct uvc_asm *a, const uint8_t *p, uint32_t n, int status)
{
    a->packets++;
    if (status < 0) {
        a->lost++;
        if (a->len) a->bad = 1;                    /* a hole in the frame being filled */
        return 0;
    }
    if (n == 0) { a->empty++; return 0; }
    if (n < 2 || p[0] < 2 || p[0] > n) {
        a->hdr_err++;
        if (a->len) a->bad = 1;
        return 0;
    }
    uint32_t h = p[0];
    uint8_t info = p[1];
    int fid = info & 1, ended = 0;
    if (a->fid >= 0 && fid != a->fid && (a->len || a->bad)) { asm_finish(a); ended = 1; }   /* no EOF: the ID toggled */
    a->fid = fid;
    if (info & 0x40) { a->err_bit++; a->bad = 1; }
    uint32_t dl = n - h;
    if (dl) {
        if (a->len + dl > a->cap) {
            if (!a->bad) a->overflow++;
            a->bad = 1;
        } else {
            memcpy(a->buf + a->len, p + h, dl);
            a->len += dl;
        }
        a->bytes += dl;
    }
    if (info & 0x02) {                              /* EOF */
        if (a->len || a->bad) { asm_finish(a); ended = 1; }
    }
    return ended;
}

/* ---------------------------------------------------------- MJPEG tables */
/* DHT with the four tables of ITU T.81 Annex K.3 (what libjpeg writes when
 * it does not optimise): DC and AC luminance (id 0), chrominance (id 1). */
const uint8_t uvc_std_dht[UVC_DHT_BYTES] = {
    0xFF, 0xC4, 0x01, 0xA2,
    /* DC luminance */
    0x00, 0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0,
    0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11,
    /* AC luminance */
    0x10, 0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 0x7D,
    0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07,
    0x22, 0x71, 0x14, 0x32, 0x81, 0x91, 0xA1, 0x08, 0x23, 0x42, 0xB1, 0xC1, 0x15, 0x52, 0xD1, 0xF0,
    0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0A, 0x16, 0x17, 0x18, 0x19, 0x1A, 0x25, 0x26, 0x27, 0x28,
    0x29, 0x2A, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3A, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49,
    0x4A, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5A, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69,
    0x6A, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7A, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89,
    0x8A, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9A, 0xA2, 0xA3, 0xA4, 0xA5, 0xA6, 0xA7,
    0xA8, 0xA9, 0xAA, 0xB2, 0xB3, 0xB4, 0xB5, 0xB6, 0xB7, 0xB8, 0xB9, 0xBA, 0xC2, 0xC3, 0xC4, 0xC5,
    0xC6, 0xC7, 0xC8, 0xC9, 0xCA, 0xD2, 0xD3, 0xD4, 0xD5, 0xD6, 0xD7, 0xD8, 0xD9, 0xDA, 0xE1, 0xE2,
    0xE3, 0xE4, 0xE5, 0xE6, 0xE7, 0xE8, 0xE9, 0xEA, 0xF1, 0xF2, 0xF3, 0xF4, 0xF5, 0xF6, 0xF7, 0xF8,
    0xF9, 0xFA,
    /* DC chrominance */
    0x01, 0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0,
    0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11,
    /* AC chrominance */
    0x11, 0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 0x77,
    0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71,
    0x13, 0x22, 0x32, 0x81, 0x08, 0x14, 0x42, 0x91, 0xA1, 0xB1, 0xC1, 0x09, 0x23, 0x33, 0x52, 0xF0,
    0x15, 0x62, 0x72, 0xD1, 0x0A, 0x16, 0x24, 0x34, 0xE1, 0x25, 0xF1, 0x17, 0x18, 0x19, 0x1A, 0x26,
    0x27, 0x28, 0x29, 0x2A, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3A, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48,
    0x49, 0x4A, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5A, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68,
    0x69, 0x6A, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7A, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87,
    0x88, 0x89, 0x8A, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9A, 0xA2, 0xA3, 0xA4, 0xA5,
    0xA6, 0xA7, 0xA8, 0xA9, 0xAA, 0xB2, 0xB3, 0xB4, 0xB5, 0xB6, 0xB7, 0xB8, 0xB9, 0xBA, 0xC2, 0xC3,
    0xC4, 0xC5, 0xC6, 0xC7, 0xC8, 0xC9, 0xCA, 0xD2, 0xD3, 0xD4, 0xD5, 0xD6, 0xD7, 0xD8, 0xD9, 0xDA,
    0xE2, 0xE3, 0xE4, 0xE5, 0xE6, 0xE7, 0xE8, 0xE9, 0xEA, 0xF2, 0xF3, 0xF4, 0xF5, 0xF6, 0xF7, 0xF8,
    0xF9, 0xFA,
};

/* the markers before the first SOS: is there a DHT? */
int uvc_mjpeg_has_dht(const uint8_t *p, size_t len)
{
    size_t i = 2;
    if (len < 4 || p[0] != 0xFF || p[1] != 0xD8) return 0;
    while (i + 4 <= len) {
        if (p[i] != 0xFF) return 0;
        int m = p[i + 1];
        if (m == 0xFF) { i++; continue; }
        if (m == 0xC4) return 1;
        if (m == 0xDA || m == 0xD9) return 0;
        if ((m >= 0xD0 && m <= 0xD7) || m == 0x01) { i += 2; continue; }
        i += 2 + (size_t)be16(p + i + 2);
    }
    return 0;
}

size_t uvc_mjpeg_fix(const uint8_t *p, size_t len, uint8_t *out, size_t cap)
{
    if (len < 4 || p[0] != 0xFF || p[1] != 0xD8) return 0;
    size_t end = len;
    /* trailing padding after EOI (some cameras fill to a fixed size) */
    for (size_t k = len; k >= 4; k--)
        if (p[k - 2] == 0xFF && p[k - 1] == 0xD9) { end = k; break; }
    int add = !uvc_mjpeg_has_dht(p, end);
    size_t n = end + (add ? UVC_DHT_BYTES : 0);
    if (n > cap) return 0;
    out[0] = 0xFF;
    out[1] = 0xD8;
    size_t o = 2;
    if (add) { memcpy(out + 2, uvc_std_dht, UVC_DHT_BYTES); o += UVC_DHT_BYTES; }
    memcpy(out + o, p + 2, end - 2);
    return n;
}

/* ---------------------------------------------------------------- scalers */
static inline uint32_t clamp255(int v) { return v < 0 ? 0u : v > 255 ? 255u : (uint32_t)v; }

void uvc_yuy2_scale(const uint8_t *src, int sw, int sh, uint32_t *dst, int dw, int dh, int dstride, int mirror)
{
    if (sw < 2 || sh < 1 || dw < 1 || dh < 1) return;
    uint32_t xstep = (uint32_t)(((uint64_t)sw << 16) / (uint32_t)dw);
    uint32_t ystep = (uint32_t)(((uint64_t)sh << 16) / (uint32_t)dh);
    uint32_t fy = ystep / 2;
    for (int y = 0; y < dh; y++, fy += ystep) {
        int sy = (int)(fy >> 16);
        if (sy >= sh) sy = sh - 1;
        const uint8_t *row = src + (size_t)sy * (size_t)sw * 2;
        uint32_t *o = dst + (size_t)y * (size_t)dstride;
        uint32_t fx = xstep / 2;
        for (int x = 0; x < dw; x++, fx += xstep) {
            int sx = (int)(fx >> 16);
            if (sx >= sw) sx = sw - 1;
            const uint8_t *pr = row + (size_t)(sx & ~1) * 2;
            int c = (int)row[(size_t)sx * 2] - 16, d = (int)pr[1] - 128, e = (int)pr[3] - 128;
            int c298 = 298 * c + 128;
            uint32_t r = clamp255((c298 + 409 * e) >> 8);
            uint32_t g = clamp255((c298 - 100 * d - 208 * e) >> 8);
            uint32_t b = clamp255((c298 + 516 * d) >> 8);
            o[mirror ? dw - 1 - x : x] = 0xFF000000u | r << 16 | g << 8 | b;
        }
    }
}

void uvc_rgb_scale(const uint32_t *src, int sw, int sh, int sstride, uint32_t *dst, int dw, int dh, int dstride,
                   int mirror)
{
    if (sw < 1 || sh < 1 || dw < 1 || dh < 1) return;
    if (sw == dw && sh == dh) {
        for (int y = 0; y < dh; y++) {
            const uint32_t *s = src + (size_t)y * (size_t)sstride;
            uint32_t *o = dst + (size_t)y * (size_t)dstride;
            if (!mirror) { for (int x = 0; x < dw; x++) o[x] = s[x] | 0xFF000000u; }
            else { for (int x = 0; x < dw; x++) o[dw - 1 - x] = s[x] | 0xFF000000u; }
        }
        return;
    }
    /* bilinear, sampling at pixel centres: s = (d + 0.5) * sw / dw - 0.5, in 16.16 */
    int64_t xstep = ((int64_t)sw << 16) / dw, ystep = ((int64_t)sh << 16) / dh;
    int64_t fy = ystep / 2 - 32768;
    for (int y = 0; y < dh; y++, fy += ystep) {
        int64_t cy = fy < 0 ? 0 : fy;
        int y0 = (int)(cy >> 16), wy = (int)((cy >> 8) & 255);
        if (y0 >= sh - 1) { y0 = sh - 1; wy = 0; }
        const uint32_t *r0 = src + (size_t)y0 * (size_t)sstride;
        const uint32_t *r1 = y0 + 1 < sh ? r0 + sstride : r0;
        uint32_t *o = dst + (size_t)y * (size_t)dstride;
        int64_t fx = xstep / 2 - 32768;
        for (int x = 0; x < dw; x++, fx += xstep) {
            int64_t cx = fx < 0 ? 0 : fx;
            int x0 = (int)(cx >> 16), wx = (int)((cx >> 8) & 255);
            if (x0 >= sw - 1) { x0 = sw - 1; wx = 0; }
            int x1 = x0 + 1 < sw ? x0 + 1 : x0;
            uint32_t a = r0[x0], b = r0[x1], c = r1[x0], d = r1[x1];
            uint32_t px = 0;
            for (int sh8 = 0; sh8 < 24; sh8 += 8) {
                int top = (int)((a >> sh8) & 255) * (256 - wx) + (int)((b >> sh8) & 255) * wx;
                int bot = (int)((c >> sh8) & 255) * (256 - wx) + (int)((d >> sh8) & 255) * wx;
                int v = (top * (256 - wy) + bot * wy + 32768) >> 16;
                px |= (uint32_t)v << sh8;
            }
            o[mirror ? dw - 1 - x : x] = 0xFF000000u | px;
        }
    }
}
