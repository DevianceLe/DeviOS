/* img_jpeg.c -- JPEG decoder (image.h): baseline and extended sequential
 * Huffman (SOF0/SOF1) and progressive Huffman (SOF2), 8-bit samples, one
 * (greyscale) or three (YCbCr, or RGB per the Adobe marker) components, any
 * sampling factors (4:4:4, 4:2:2, 4:2:0, 4:4:0 with libjpeg's "fancy"
 * triangle upsampling, others by replication), restart intervals.
 *
 * The IDCT is the accurate integer one (libjpeg's islow algorithm), computed
 * in 64-bit so hostile coefficients cannot overflow.  Every scan stores raw
 * coefficients, dequantised and transformed once at the end, so baseline and
 * progressive share one path.  Corrupt entropy data decodes as zeros (like
 * libjpeg's warnings); a truncated file still gives the part decoded.
 * Pure: no globals. */
#include "image.h"
#include "klib.h"

int br_jpeg_decode(const uint8_t *p, size_t len, struct image *out);
int br_jpeg_probe(const uint8_t *p, size_t len, int *w, int *h);

static const uint8_t dezigzag[64 + 16] = {
    0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5,
    12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
    /* extra entries so a corrupt run past 63 lands harmlessly */
    63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63
};

#define JFAST 9

struct jhuff {
    uint8_t  fast[1 << JFAST];   /* index into code/size/values, 255 = slow */
    uint16_t code[256];
    uint8_t  values[256];
    uint8_t  size[257];
    uint32_t maxcode[18];
    int      delta[17];
    int      ok;
};

struct jcomp {
    int id, h, v, tq;
    int td, ta;
    int bw, bh;                  /* blocks allocated (MCU-padded) */
    int cw, ch;                  /* samples: ceil(W * h / hmax) x ceil(H * v / vmax) */
    int16_t *coef;               /* bw * bh * 64, natural order */
    uint8_t *plane;              /* bw * 8 x bh * 8 */
    int dcpred;
};

struct jdec {
    const uint8_t *p;
    size_t len, pos;
    uint64_t bits;
    int nbits;
    int marker;                  /* a marker hit inside entropy data, 0 = none */
    uint32_t pad_bytes;          /* zero bytes fed after a marker or the end */
    int w, h, ncomp, progressive, hmax, vmax, mcux, mcuy;
    int restart;
    int adobe, adobe_transform;
    struct jcomp c[3];
    uint16_t q[4][64];           /* natural order */
    int qok[4];
    struct jhuff hd[4], ha[4];
    /* the current scan */
    int ns, sc[3], ss, se, ah, al;
    int eobrun;
    int frame;
};

/* -------------------------------------------------------------- bit input */
static void jfill(struct jdec *j)
{
    while (j->nbits <= 56) {
        uint32_t b = 0;
        if (!j->marker && j->pos < j->len) {
            b = j->p[j->pos];
            if (b == 0xFF) {
                uint32_t c = j->pos + 1 < j->len ? j->p[j->pos + 1] : 0xD9;
                if (c == 0) j->pos += 2;
                else { j->marker = (int)c; b = 0; j->pad_bytes++; }
            } else j->pos++;
        } else j->pad_bytes++;
        j->bits |= (uint64_t)b << (56 - j->nbits);
        j->nbits += 8;
    }
}

static inline int jbits(struct jdec *j, int n)
{
    if (!n) return 0;
    if (j->nbits < n) jfill(j);
    int v = (int)(j->bits >> (64 - n));
    j->bits <<= n;
    j->nbits -= n;
    return v;
}

static inline int jbit(struct jdec *j) { return jbits(j, 1); }

static inline int extend(int v, int n) { return v < (1 << (n - 1)) ? v - (1 << n) + 1 : v; }

static int jhuff_build(struct jhuff *h, const uint8_t *count)
{
    int k = 0, code = 0, i, j;
    for (i = 0; i < 16; i++)
        for (j = 0; j < count[i]; j++) {
            if (k >= 256) return -EINVAL;
            h->size[k++] = (uint8_t)(i + 1);
        }
    h->size[k] = 0;
    k = 0;
    for (j = 1; j <= 16; j++) {
        h->delta[j] = k - code;
        if (h->size[k] == j) {
            while (h->size[k] == j) h->code[k++] = (uint16_t)code++;
            if ((uint32_t)code - 1 >= (1u << j)) return -EINVAL;
        }
        h->maxcode[j] = (uint32_t)code << (16 - j);
        code <<= 1;
    }
    h->maxcode[17] = 0xFFFFFFFFu;
    memset(h->fast, 255, sizeof h->fast);
    for (i = 0; i < k; i++) {
        int s = h->size[i];
        if (s <= JFAST) {
            int c = h->code[i] << (JFAST - s), m = 1 << (JFAST - s);
            for (j = 0; j < m; j++) h->fast[c + j] = (uint8_t)i;
        }
    }
    h->ok = 1;
    return 0;
}

static int jdecode(struct jdec *j, const struct jhuff *h)
{
    if (j->nbits < 16) jfill(j);
    int k = h->fast[j->bits >> (64 - JFAST)];
    if (k < 255) {
        int s = h->size[k];
        j->bits <<= s;
        j->nbits -= s;
        return h->values[k];
    }
    uint32_t t = (uint32_t)(j->bits >> 48);
    for (k = JFAST + 1; ; k++)
        if (t < h->maxcode[k]) break;
    if (k == 17) { j->bits <<= 16; j->nbits -= 16; return -1; }
    int c = (int)(j->bits >> (64 - k)) + h->delta[k];
    if (c < 0 || c >= 256) return -1;
    j->bits <<= k;
    j->nbits -= k;
    return h->values[c];
}

/* ---------------------------------------------------------- block decoding */
static void block_baseline(struct jdec *j, struct jcomp *c, int16_t *blk)
{
    const struct jhuff *hd = &j->hd[c->td], *ha = &j->ha[c->ta];
    int t = jdecode(j, hd);
    if (t < 0 || t > 16) t = 0;
    int diff = t ? extend(jbits(j, t), t) : 0;
    c->dcpred = (int16_t)(c->dcpred + diff);
    blk[0] = (int16_t)c->dcpred;
    for (int k = 1; k < 64; ) {
        int rs = jdecode(j, ha);
        if (rs < 0) return;
        int r = rs >> 4, s = rs & 15;
        if (!s) {
            if (r != 15) return;
            k += 16;
            continue;
        }
        k += r;
        if (k > 63) return;
        blk[dezigzag[k++]] = (int16_t)extend(jbits(j, s), s);
    }
}

static void block_dc_prog(struct jdec *j, struct jcomp *c, int16_t *blk)
{
    if (!j->ah) {
        int t = jdecode(j, &j->hd[c->td]);
        if (t < 0 || t > 16) t = 0;
        int diff = t ? extend(jbits(j, t), t) : 0;
        c->dcpred = (int16_t)(c->dcpred + diff);
        blk[0] = (int16_t)(c->dcpred * (1 << j->al));
    } else if (jbit(j)) {
        blk[0] = (int16_t)(blk[0] | (1 << j->al));
    }
}

static void block_ac_prog(struct jdec *j, struct jcomp *c, int16_t *blk)
{
    const struct jhuff *ha = &j->ha[c->ta];
    int k;
    if (!j->ah) {
        if (j->eobrun) { j->eobrun--; return; }
        for (k = j->ss; k <= j->se; ) {
            int rs = jdecode(j, ha);
            if (rs < 0) return;
            int r = rs >> 4, s = rs & 15;
            if (!s) {
                if (r < 15) {
                    j->eobrun = (1 << r) - 1;
                    if (r) j->eobrun += jbits(j, r);
                    return;
                }
                k += 16;
            } else {
                k += r;
                if (k > 63) return;
                blk[dezigzag[k++]] = (int16_t)(extend(jbits(j, s), s) * (1 << j->al));
            }
        }
        return;
    }
    /* refinement */
    int bit = 1 << j->al;
    if (j->eobrun) {
        j->eobrun--;
        for (k = j->ss; k <= j->se; k++) {
            int16_t *pz = &blk[dezigzag[k]];
            if (*pz && jbit(j) && !(*pz & bit)) *pz = (int16_t)(*pz > 0 ? *pz + bit : *pz - bit);
        }
        return;
    }
    k = j->ss;
    do {
        int rs = jdecode(j, ha);
        if (rs < 0) return;
        int s = rs & 15, r = rs >> 4;
        if (!s) {
            if (r < 15) {
                j->eobrun = (1 << r) - 1;
                if (r) j->eobrun += jbits(j, r);
                r = 64;
            }
        } else {
            if (s != 1) return;
            s = jbit(j) ? bit : -bit;
        }
        while (k <= j->se) {
            int16_t *pz = &blk[dezigzag[k++]];
            if (*pz) {
                if (jbit(j) && !(*pz & bit)) *pz = (int16_t)(*pz > 0 ? *pz + bit : *pz - bit);
            } else {
                if (!r) { *pz = (int16_t)s; break; }
                r--;
            }
        }
    } while (k <= j->se);
}

static void decode_block(struct jdec *j, struct jcomp *c, int bx, int by)
{
    int16_t *blk = c->coef + ((size_t)by * c->bw + bx) * 64;
    if (!j->progressive) block_baseline(j, c, blk);
    else if (j->ss == 0) block_dc_prog(j, c, blk);
    else block_ac_prog(j, c, blk);
}

/* after a restart interval: drop the bit buffer, find and eat RSTn */
static void jrestart(struct jdec *j)
{
    j->bits = 0;
    j->nbits = 0;
    if (!j->marker) {
        while (j->pos + 1 < j->len) {
            if (j->p[j->pos] == 0xFF && j->p[j->pos + 1] != 0 && j->p[j->pos + 1] != 0xFF) {
                j->marker = j->p[j->pos + 1];
                break;
            }
            j->pos++;
        }
    }
    if (j->marker >= 0xD0 && j->marker <= 0xD7) {
        j->pos += 2;
        j->marker = 0;
    }
    j->pad_bytes = 0;
    j->eobrun = 0;
    for (int i = 0; i < j->ncomp; i++) j->c[i].dcpred = 0;
}

static void decode_scan(struct jdec *j)
{
    int n = 0;
    j->bits = 0;
    j->nbits = 0;
    j->marker = 0;
    j->pad_bytes = 0;
    j->eobrun = 0;
    for (int i = 0; i < j->ncomp; i++) j->c[i].dcpred = 0;
    if (j->ns == 1) {
        struct jcomp *c = &j->c[j->sc[0]];
        int nbx = (c->cw + 7) / 8, nby = (c->ch + 7) / 8;
        for (int by = 0; by < nby; by++)
            for (int bx = 0; bx < nbx; bx++) {
                if (j->restart && n && n % j->restart == 0) jrestart(j);
                n++;
                decode_block(j, c, bx, by);
                if (j->pad_bytes > 1024) return;        /* data ran out long ago */
            }
        return;
    }
    for (int my = 0; my < j->mcuy; my++)
        for (int mx = 0; mx < j->mcux; mx++) {
            if (j->restart && n && n % j->restart == 0) jrestart(j);
            n++;
            for (int s = 0; s < j->ns; s++) {
                struct jcomp *c = &j->c[j->sc[s]];
                for (int y = 0; y < c->v; y++)
                    for (int x = 0; x < c->h; x++)
                        decode_block(j, c, mx * c->h + x, my * c->v + y);
            }
            if (j->pad_bytes > 1024) return;
        }
}

/* ------------------------------------------------------------------- IDCT */
#define CONST_BITS 13
#define PASS1_BITS 2
#define F0298 2446L
#define F0390 3196L
#define F0541 4433L
#define F0765 6270L
#define F0899 7373L
#define F1175 9633L
#define F1501 12299L
#define F1847 15137L
#define F1961 16069L
#define F2053 16819L
#define F2562 20995L
#define F3072 25172L
#define DESCALE(x, n) (((x) + (1L << ((n) - 1))) >> (n))

static inline uint8_t clamp8(long v) { return v < 0 ? 0 : v > 255 ? 255 : (uint8_t)v; }

static void idct_block(const int16_t *in, const uint16_t *q, uint8_t *out, int stride)
{
    long ws[64];
    for (int col = 0; col < 8; col++) {
        const int16_t *ip = in + col;
        const uint16_t *qp = q + col;
        long *w = ws + col;
        if (!ip[8] && !ip[16] && !ip[24] && !ip[32] && !ip[40] && !ip[48] && !ip[56]) {
            long dc = (long)ip[0] * qp[0] * (1 << PASS1_BITS);
            for (int r = 0; r < 8; r++) w[r * 8] = dc;
            continue;
        }
        long z1, z2, z3, z4, z5, t0, t1, t2, t3, t10, t11, t12, t13;
        z2 = (long)ip[16] * qp[16];
        z3 = (long)ip[48] * qp[48];
        z1 = (z2 + z3) * F0541;
        t2 = z1 - z3 * F1847;
        t3 = z1 + z2 * F0765;
        z2 = (long)ip[0] * qp[0];
        z3 = (long)ip[32] * qp[32];
        t0 = (z2 + z3) * (1L << CONST_BITS);
        t1 = (z2 - z3) * (1L << CONST_BITS);
        t10 = t0 + t3; t13 = t0 - t3; t11 = t1 + t2; t12 = t1 - t2;
        t0 = (long)ip[56] * qp[56];
        t1 = (long)ip[40] * qp[40];
        t2 = (long)ip[24] * qp[24];
        t3 = (long)ip[8] * qp[8];
        z1 = t0 + t3; z2 = t1 + t2; z3 = t0 + t2; z4 = t1 + t3;
        z5 = (z3 + z4) * F1175;
        t0 *= F0298; t1 *= F2053; t2 *= F3072; t3 *= F1501;
        z1 *= -F0899; z2 *= -F2562; z3 *= -F1961; z4 *= -F0390;
        z3 += z5; z4 += z5;
        t0 += z1 + z3; t1 += z2 + z4; t2 += z2 + z3; t3 += z1 + z4;
        w[0]  = DESCALE(t10 + t3, CONST_BITS - PASS1_BITS);
        w[56] = DESCALE(t10 - t3, CONST_BITS - PASS1_BITS);
        w[8]  = DESCALE(t11 + t2, CONST_BITS - PASS1_BITS);
        w[48] = DESCALE(t11 - t2, CONST_BITS - PASS1_BITS);
        w[16] = DESCALE(t12 + t1, CONST_BITS - PASS1_BITS);
        w[40] = DESCALE(t12 - t1, CONST_BITS - PASS1_BITS);
        w[24] = DESCALE(t13 + t0, CONST_BITS - PASS1_BITS);
        w[32] = DESCALE(t13 - t0, CONST_BITS - PASS1_BITS);
    }
    for (int row = 0; row < 8; row++) {
        const long *w = ws + row * 8;
        uint8_t *o = out + (size_t)row * stride;
        if (!w[1] && !w[2] && !w[3] && !w[4] && !w[5] && !w[6] && !w[7]) {
            uint8_t v = clamp8(DESCALE(w[0], PASS1_BITS + 3) + 128);
            for (int i = 0; i < 8; i++) o[i] = v;
            continue;
        }
        long z1, z2, z3, z4, z5, t0, t1, t2, t3, t10, t11, t12, t13;
        z2 = w[2]; z3 = w[6];
        z1 = (z2 + z3) * F0541;
        t2 = z1 - z3 * F1847;
        t3 = z1 + z2 * F0765;
        t0 = (w[0] + w[4]) * (1L << CONST_BITS);
        t1 = (w[0] - w[4]) * (1L << CONST_BITS);
        t10 = t0 + t3; t13 = t0 - t3; t11 = t1 + t2; t12 = t1 - t2;
        t0 = w[7]; t1 = w[5]; t2 = w[3]; t3 = w[1];
        z1 = t0 + t3; z2 = t1 + t2; z3 = t0 + t2; z4 = t1 + t3;
        z5 = (z3 + z4) * F1175;
        t0 *= F0298; t1 *= F2053; t2 *= F3072; t3 *= F1501;
        z1 *= -F0899; z2 *= -F2562; z3 *= -F1961; z4 *= -F0390;
        z3 += z5; z4 += z5;
        t0 += z1 + z3; t1 += z2 + z4; t2 += z2 + z3; t3 += z1 + z4;
        const int S = CONST_BITS + PASS1_BITS + 3;
        o[0] = clamp8(DESCALE(t10 + t3, S) + 128);
        o[7] = clamp8(DESCALE(t10 - t3, S) + 128);
        o[1] = clamp8(DESCALE(t11 + t2, S) + 128);
        o[6] = clamp8(DESCALE(t11 - t2, S) + 128);
        o[2] = clamp8(DESCALE(t12 + t1, S) + 128);
        o[5] = clamp8(DESCALE(t12 - t1, S) + 128);
        o[3] = clamp8(DESCALE(t13 + t0, S) + 128);
        o[4] = clamp8(DESCALE(t13 - t0, S) + 128);
    }
}

/* ------------------------------------------------------------- upsampling
 * One output row (full width) of component c for image row y. */
static void comp_row(const struct jdec *j, const struct jcomp *c, int y, uint8_t *dst, uint8_t *tmp)
{
    int stride = c->bw * 8, hs = j->hmax / c->h, vs = j->vmax / c->v;
    int W = j->w, cw = c->cw;
    if (hs == 1 && vs == 1) {
        memcpy(dst, c->plane + (size_t)y * stride, (size_t)W);
        return;
    }
    if (vs == 1 && hs == 2) {
        const uint8_t *in = c->plane + (size_t)y * stride;
        if (cw == 1) { for (int x = 0; x < W; x++) dst[x] = in[0]; return; }
        uint8_t *o = tmp;
        *o++ = in[0];
        *o++ = (uint8_t)((in[0] * 3 + in[1] + 2) >> 2);
        for (int i = 1; i < cw - 1; i++) {
            int v = in[i] * 3;
            *o++ = (uint8_t)((v + in[i - 1] + 1) >> 2);
            *o++ = (uint8_t)((v + in[i + 1] + 2) >> 2);
        }
        *o++ = (uint8_t)((in[cw - 1] * 3 + in[cw - 2] + 1) >> 2);
        *o++ = in[cw - 1];
        memcpy(dst, tmp, (size_t)W);
        return;
    }
    if (vs == 2 && (hs == 2 || hs == 1)) {
        int iy = y / 2, ny = (y & 1) ? iy + 1 : iy - 1;
        if (ny < 0) ny = 0;
        if (ny > c->ch - 1) ny = c->ch - 1;
        if (iy > c->ch - 1) iy = c->ch - 1;
        const uint8_t *i0 = c->plane + (size_t)iy * stride, *i1 = c->plane + (size_t)ny * stride;
        if (hs == 1) {
            int bias = (y & 1) ? 2 : 1;
            for (int x = 0; x < W; x++) dst[x] = (uint8_t)((i0[x] * 3 + i1[x] + bias) >> 2);
            return;
        }
        uint8_t *o = tmp;
        int this = i0[0] * 3 + i1[0];
        if (cw == 1) {
            uint8_t v = (uint8_t)((this * 4 + 8) >> 4);
            for (int x = 0; x < W; x++) dst[x] = v;
            return;
        }
        int next = i0[1] * 3 + i1[1], last;
        *o++ = (uint8_t)((this * 4 + 8) >> 4);
        *o++ = (uint8_t)((this * 3 + next + 7) >> 4);
        last = this; this = next;
        for (int i = 2; i < cw; i++) {
            next = i0[i] * 3 + i1[i];
            *o++ = (uint8_t)((this * 3 + last + 8) >> 4);
            *o++ = (uint8_t)((this * 3 + next + 7) >> 4);
            last = this; this = next;
        }
        *o++ = (uint8_t)((this * 3 + last + 8) >> 4);
        *o++ = (uint8_t)((this * 4 + 7) >> 4);
        memcpy(dst, tmp, (size_t)W);
        return;
    }
    /* anything else: replicate */
    int sy = y / vs;
    if (sy > c->ch - 1) sy = c->ch - 1;
    const uint8_t *in = c->plane + (size_t)sy * stride;
    for (int x = 0; x < W; x++) dst[x] = in[x / hs];
}

/* ---------------------------------------------------------------- markers */
static int parse_sof(struct jdec *j, const uint8_t *s, int n)
{
    if (j->frame) return -EINVAL;
    if (n < 6) return -EINVAL;
    if (s[0] != 8) return -EOPNOTSUPP;
    j->h = get_be16(s + 1);
    j->w = get_be16(s + 3);
    j->ncomp = s[5];
    if (!j->h) return -EOPNOTSUPP;                 /* DNL */
    if (!j->w) return -EINVAL;
    if (j->ncomp == 4) return -EOPNOTSUPP;         /* CMYK */
    if (j->ncomp != 1 && j->ncomp != 3) return -EINVAL;
    if (n < 6 + 3 * j->ncomp) return -EINVAL;
    if ((uint64_t)j->w * j->h > IMAGE_MAX_PIXELS) return -EFBIG;
    j->hmax = j->vmax = 1;
    for (int i = 0; i < j->ncomp; i++) {
        struct jcomp *c = &j->c[i];
        c->id = s[6 + i * 3];
        c->h = s[7 + i * 3] >> 4;
        c->v = s[7 + i * 3] & 15;
        c->tq = s[8 + i * 3];
        if (c->h < 1 || c->h > 4 || c->v < 1 || c->v > 4 || c->tq > 3) return -EINVAL;
        if (c->h > j->hmax) j->hmax = c->h;
        if (c->v > j->vmax) j->vmax = c->v;
    }
    if (j->ncomp == 1) { j->c[0].h = j->c[0].v = 1; j->hmax = j->vmax = 1; }
    for (int i = 0; i < j->ncomp; i++)
        if (j->hmax % j->c[i].h || j->vmax % j->c[i].v) return -EOPNOTSUPP;
    j->mcux = (j->w + 8 * j->hmax - 1) / (8 * j->hmax);
    j->mcuy = (j->h + 8 * j->vmax - 1) / (8 * j->vmax);
    for (int i = 0; i < j->ncomp; i++) {
        struct jcomp *c = &j->c[i];
        c->bw = j->mcux * c->h;
        c->bh = j->mcuy * c->v;
        c->cw = (j->w * c->h + j->hmax - 1) / j->hmax;
        c->ch = (j->h * c->v + j->vmax - 1) / j->vmax;
        c->coef = kzalloc((size_t)c->bw * c->bh * 64 * sizeof(int16_t));
        if (!c->coef) return -ENOMEM;
    }
    j->frame = 1;
    return 0;
}

static int parse_sos(struct jdec *j, const uint8_t *s, int n)
{
    if (!j->frame || n < 1) return -EINVAL;
    j->ns = s[0];
    if (j->ns < 1 || j->ns > j->ncomp || n < 4 + 2 * j->ns) return -EINVAL;
    for (int i = 0; i < j->ns; i++) {
        int id = s[1 + i * 2], k;
        for (k = 0; k < j->ncomp; k++) if (j->c[k].id == id) break;
        if (k == j->ncomp) return -EINVAL;
        j->sc[i] = k;
        j->c[k].td = s[2 + i * 2] >> 4;
        j->c[k].ta = s[2 + i * 2] & 15;
        if (j->c[k].td > 3 || j->c[k].ta > 3) return -EINVAL;
    }
    const uint8_t *t = s + 1 + 2 * j->ns;
    j->ss = t[0];
    j->se = t[1];
    j->ah = t[2] >> 4;
    j->al = t[2] & 15;
    if (j->progressive) {
        if (j->ss > 63 || j->se > 63 || j->ss > j->se || j->ah > 13 || j->al > 13) return -EINVAL;
        if (j->ss == 0 && j->se != 0) return -EINVAL;
        if (j->ss != 0 && j->ns != 1) return -EINVAL;
    } else {
        j->ss = 0;
        j->se = 63;
        j->ah = j->al = 0;
    }
    /* the tables this scan needs must exist */
    for (int i = 0; i < j->ns; i++) {
        struct jcomp *c = &j->c[j->sc[i]];
        if (j->ss == 0 && !j->ah && !j->hd[c->td].ok) return -EINVAL;
        if (j->se > 0 && !j->ha[c->ta].ok) return -EINVAL;
    }
    return 0;
}

int br_jpeg_probe(const uint8_t *p, size_t len, int *w, int *h)
{
    size_t pos = 2;
    if (len < 4 || p[0] != 0xFF || p[1] != 0xD8) return -EINVAL;
    while (pos + 4 <= len) {
        if (p[pos] != 0xFF) { pos++; continue; }
        int m = p[pos + 1];
        if (m == 0xFF) { pos++; continue; }
        if (m == 0xD8 || (m >= 0xD0 && m <= 0xD7) || m == 0x01) { pos += 2; continue; }
        if (m == 0xD9 || m == 0xDA) break;
        size_t n = get_be16(p + pos + 2);
        if (n < 2 || pos + 2 + n > len) break;
        if (m >= 0xC0 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC) {
            if (n < 8) return -EINVAL;
            *h = get_be16(p + pos + 5);
            *w = get_be16(p + pos + 7);
            return *w && *h ? 0 : -EINVAL;
        }
        pos += 2 + n;
    }
    return -EINVAL;
}

static void jfree(struct jdec *j)
{
    for (int i = 0; i < 3; i++) {
        kmfree(j->c[i].coef);
        kmfree(j->c[i].plane);
    }
    kmfree(j);
}

int br_jpeg_decode(const uint8_t *p, size_t len, struct image *out)
{
    struct jdec *j;
    int e = -EINVAL, scans = 0;
    memset(out, 0, sizeof *out);
    if (len < 4 || p[0] != 0xFF || p[1] != 0xD8) return -EINVAL;
    j = kzalloc(sizeof *j);
    if (!j) return -ENOMEM;
    j->p = p;
    j->len = len;
    j->pos = 2;
    for (;;) {
        /* find the next marker */
        while (j->pos < len && p[j->pos] != 0xFF) j->pos++;
        while (j->pos + 1 < len && p[j->pos + 1] == 0xFF) j->pos++;
        if (j->pos + 1 >= len) break;
        int m = p[j->pos + 1];
        j->pos += 2;
        if (m == 0xD9) break;
        if (m == 0xD8 || (m >= 0xD0 && m <= 0xD7) || m == 0x01 || m == 0) continue;
        if (j->pos + 2 > len) break;
        int n = get_be16(p + j->pos) - 2;
        const uint8_t *s = p + j->pos + 2;
        if (n < 0 || j->pos + 2 + (size_t)n > len) { e = -EINVAL; goto done; }
        j->pos += 2 + (size_t)n;
        switch (m) {
        case 0xC0: case 0xC1: case 0xC2:
            j->progressive = m == 0xC2;
            if ((e = parse_sof(j, s, n))) goto done;
            break;
        case 0xC3: case 0xC5: case 0xC6: case 0xC7: case 0xC9: case 0xCA: case 0xCB:
        case 0xCD: case 0xCE: case 0xCF:
            e = -EOPNOTSUPP;
            goto done;
        case 0xC4:                                     /* DHT */
            while (n >= 17) {
                int tc = s[0] >> 4, th = s[0] & 15, total = 0;
                if (tc > 1 || th > 3) { e = -EINVAL; goto done; }
                for (int i = 0; i < 16; i++) total += s[1 + i];
                if (total > 256 || n < 17 + total) { e = -EINVAL; goto done; }
                struct jhuff *h = tc ? &j->ha[th] : &j->hd[th];
                if (jhuff_build(h, s + 1)) { e = -EINVAL; goto done; }
                memcpy(h->values, s + 17, (size_t)total);
                s += 17 + total;
                n -= 17 + total;
            }
            break;
        case 0xDB:                                     /* DQT */
            while (n >= 65) {
                int pq = s[0] >> 4, tq = s[0] & 15;
                if (tq > 3 || pq > 1 || n < 65 + 64 * pq) { e = -EINVAL; goto done; }
                for (int i = 0; i < 64; i++)
                    j->q[tq][dezigzag[i]] = pq ? get_be16(s + 1 + i * 2) : s[1 + i];
                j->qok[tq] = 1;
                s += 65 + 64 * pq;
                n -= 65 + 64 * pq;
            }
            break;
        case 0xDD:                                     /* DRI */
            if (n >= 2) j->restart = get_be16(s);
            break;
        case 0xEE:                                     /* APP14 Adobe */
            if (n >= 12 && !memcmp(s, "Adobe", 5)) { j->adobe = 1; j->adobe_transform = s[11]; }
            break;
        case 0xDA:                                     /* SOS */
            if ((e = parse_sos(j, s, n))) goto done;
            decode_scan(j);
            scans++;
            /* go on at the marker the entropy data ended at (pos is on its
             * 0xFF when one was hit) */
            if (!j->marker) {
                while (j->pos + 1 < len && !(p[j->pos] == 0xFF && p[j->pos + 1] != 0 &&
                                              !(p[j->pos + 1] >= 0xD0 && p[j->pos + 1] <= 0xD7)))
                    j->pos++;
            }
            break;
        default:
            break;                                     /* APPn, COM ...: skipped */
        }
    }
    e = -EINVAL;
    if (!j->frame || !scans) goto done;
    for (int i = 0; i < j->ncomp; i++)
        if (!j->qok[j->c[i].tq]) goto done;

    /* dequantise + IDCT every block */
    for (int i = 0; i < j->ncomp; i++) {
        struct jcomp *c = &j->c[i];
        int stride = c->bw * 8;
        c->plane = kmalloc((size_t)stride * c->bh * 8);
        if (!c->plane) { e = -ENOMEM; goto done; }
        for (int by = 0; by < c->bh; by++)
            for (int bx = 0; bx < c->bw; bx++)
                idct_block(c->coef + ((size_t)by * c->bw + bx) * 64, j->q[c->tq],
                           c->plane + (size_t)by * 8 * stride + bx * 8, stride);
        kmfree(c->coef);
        c->coef = 0;
    }

    /* colour conversion */
    uint32_t *px = kmalloc((size_t)j->w * j->h * 4);
    uint8_t *rows = kmalloc((size_t)(j->w + 16) * 4 * 2);
    if (!px || !rows) { kmfree(px); kmfree(rows); e = -ENOMEM; goto done; }
    uint8_t *r0 = rows, *r1 = rows + j->w + 16, *r2 = rows + 2 * (j->w + 16), *tmp = rows + 3 * (j->w + 16);
    int rgb = j->ncomp == 3 && ((j->adobe && j->adobe_transform == 0) ||
                                (!j->adobe && j->c[0].id == 'R' && j->c[1].id == 'G' && j->c[2].id == 'B'));
    for (int y = 0; y < j->h; y++) {
        uint32_t *o = px + (size_t)y * j->w;
        comp_row(j, &j->c[0], y, r0, tmp);
        if (j->ncomp == 1) {
            for (int x = 0; x < j->w; x++)
                o[x] = 0xFF000000u | (uint32_t)r0[x] << 16 | (uint32_t)r0[x] << 8 | r0[x];
            continue;
        }
        comp_row(j, &j->c[1], y, r1, tmp);
        comp_row(j, &j->c[2], y, r2, tmp);
        for (int x = 0; x < j->w; x++) {
            int Y = r0[x], cb = r1[x] - 128, cr = r2[x] - 128, R, G, B;
            if (rgb) { R = r0[x]; G = r1[x]; B = r2[x]; }
            else {
                R = Y + ((91881 * cr + 32768) >> 16);
                G = Y + ((-22554 * cb + 32768 - 46802 * cr) >> 16);
                B = Y + ((116130 * cb + 32768) >> 16);
            }
            o[x] = 0xFF000000u | (uint32_t)clamp8(R) << 16 | (uint32_t)clamp8(G) << 8 | clamp8(B);
        }
    }
    kmfree(rows);
    out->w = j->w;
    out->h = j->h;
    out->stride = j->w;
    out->px = px;
    out->has_alpha = 0;
    e = 0;
done:
    jfree(j);
    return e;
}
