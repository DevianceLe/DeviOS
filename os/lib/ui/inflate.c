/* inflate.c -- DEFLATE (RFC 1951) with zlib (RFC 1950) and gzip (RFC 1952)
 * wrappers, CRC-32 and Adler-32 (image.h).
 *
 * Pure functions over the caller's buffers: no globals except the CRC table,
 * which is built once (idempotently, so two CPUs racing to build it write the
 * same bytes).  Every length is checked; hostile input ends in -EINVAL, an
 * output that would pass max_out in -EFBIG.
 *
 * Huffman decoding follows the classic canonical scheme with a 9-bit fast
 * lookup table and a per-length slow path. Built -O2. */
#include "image.h"
#include "klib.h"

#define FAST_BITS 9
#define FAST_MASK ((1 << FAST_BITS) - 1)

struct huff {
    uint16_t fast[1 << FAST_BITS];  /* (len << 9) | symbol, 0 = slow path */
    uint16_t firstcode[17];
    int32_t  maxcode[18];
    uint16_t firstsym[17];
    uint8_t  size[288];
    uint16_t value[288];
};

struct inf {
    const uint8_t *in, *end;
    uint64_t bits;
    int nbits;
    int over;                        /* bytes of zero padding fed past the end */
    uint8_t *out;
    size_t len, cap, max;
    struct huff lit, dist;
};

static int bitrev(int v, int n)
{
    int r = 0;
    while (n--) { r = (r << 1) | (v & 1); v >>= 1; }
    return r;
}

static int huff_build(struct huff *h, const uint8_t *lens, int n)
{
    int count[17] = { 0 }, next[17];
    memset(h->fast, 0, sizeof h->fast);
    for (int i = 0; i < n; i++) count[lens[i]]++;
    count[0] = 0;
    int code = 0, k = 0;
    for (int i = 1; i < 16; i++) {
        next[i] = code;
        h->firstcode[i] = (uint16_t)code;
        h->firstsym[i] = (uint16_t)k;
        code += count[i];
        if (count[i] && code - 1 >= (1 << i)) return -EINVAL;   /* oversubscribed */
        h->maxcode[i] = code << (16 - i);
        code <<= 1;
        k += count[i];
    }
    h->maxcode[16] = 0x10000;
    h->maxcode[17] = 0x7FFFFFFF;
    for (int i = 0; i < n; i++) {
        int s = lens[i];
        if (!s) continue;
        int c = next[s] - h->firstcode[s] + h->firstsym[s];
        h->size[c] = (uint8_t)s;
        h->value[c] = (uint16_t)i;
        if (s <= FAST_BITS) {
            int j = bitrev(next[s], s);
            while (j < (1 << FAST_BITS)) {
                h->fast[j] = (uint16_t)((s << 9) | i);
                j += 1 << s;
            }
        }
        next[s]++;
    }
    return 0;
}

static inline void refill(struct inf *z)
{
    while (z->nbits <= 56) {
        uint64_t b;
        if (z->in < z->end) b = *z->in++;
        else { b = 0; z->over++; }
        z->bits |= b << z->nbits;
        z->nbits += 8;
    }
}

static inline uint32_t getbits(struct inf *z, int n)
{
    if (z->nbits < n) refill(z);
    uint32_t v = (uint32_t)(z->bits & ((1ull << n) - 1));
    z->bits >>= n;
    z->nbits -= n;
    return v;
}

static int huff_decode(struct inf *z, const struct huff *h)
{
    if (z->nbits < 16) refill(z);
    int f = h->fast[z->bits & FAST_MASK];
    if (f) {
        int s = f >> 9;
        z->bits >>= s;
        z->nbits -= s;
        return f & 511;
    }
    int k = bitrev((int)(z->bits & 0xFFFF), 16), s;
    for (s = FAST_BITS + 1; ; s++)
        if (k < h->maxcode[s]) break;
    if (s >= 16) return -1;
    int c = (k >> (16 - s)) - h->firstcode[s] + h->firstsym[s];
    if (c < 0 || c >= 288 || h->size[c] != s) return -1;
    z->bits >>= s;
    z->nbits -= s;
    return h->value[c];
}

static int grow(struct inf *z, size_t need)
{
    if (need <= z->cap) return 0;
    if (need > z->max) return -EFBIG;
    size_t c = z->cap ? z->cap : 256;
    while (c < need) c = c > ((size_t)-1) / 2 ? need : c * 2;
    if (c > z->max) c = z->max;
    uint8_t *p = krealloc(z->out, c ? c : 1);
    if (!p) return -ENOMEM;
    z->out = p;
    z->cap = c;
    return 0;
}

static const uint16_t len_base[31] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
                                       35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258, 0, 0 };
static const uint8_t len_extra[31] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
                                       3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0, 0, 0 };
static const uint16_t dist_base[32] = { 1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
                                        257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145,
                                        8193, 12289, 16385, 24577, 0, 0 };
static const uint8_t dist_extra[32] = { 0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
                                        7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13, 0, 0 };

static int block_codes(struct inf *z)
{
    for (;;) {
        int sym = huff_decode(z, &z->lit);
        if (z->over > 8) return -EINVAL;
        if (sym < 0) return -EINVAL;
        if (sym < 256) {
            if (z->len >= z->cap) { int e = grow(z, z->len + 1); if (e) return e; }
            z->out[z->len++] = (uint8_t)sym;
            continue;
        }
        if (sym == 256) return 0;
        sym -= 257;
        if (sym >= 29) return -EINVAL;
        size_t len = len_base[sym] + getbits(z, len_extra[sym]);
        int ds = huff_decode(z, &z->dist);
        if (ds < 0 || ds >= 30) return -EINVAL;
        size_t dist = dist_base[ds] + getbits(z, dist_extra[ds]);
        if (dist > z->len) return -EINVAL;
        if (z->len + len > z->cap) { int e = grow(z, z->len + len); if (e) return e; }
        uint8_t *d = z->out + z->len;
        const uint8_t *s = d - dist;
        if (dist == 1) memset(d, *s, len);
        else if (dist >= len) memcpy(d, s, len);
        else for (size_t i = 0; i < len; i++) d[i] = s[i];
        z->len += len;
    }
}

static int fixed_tables(struct inf *z)
{
    uint8_t l[288];
    for (int i = 0; i < 144; i++) l[i] = 8;
    for (int i = 144; i < 256; i++) l[i] = 9;
    for (int i = 256; i < 280; i++) l[i] = 7;
    for (int i = 280; i < 288; i++) l[i] = 8;
    if (huff_build(&z->lit, l, 288)) return -EINVAL;
    for (int i = 0; i < 30; i++) l[i] = 5;
    return huff_build(&z->dist, l, 30) ? -EINVAL : 0;
}

static int dynamic_tables(struct inf *z)
{
    static const uint8_t order[19] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15 };
    struct huff *cl = &z->dist;            /* reused as the code-length code */
    uint8_t lens[286 + 32], cll[19];
    int hlit = (int)getbits(z, 5) + 257, hdist = (int)getbits(z, 5) + 1, hclen = (int)getbits(z, 4) + 4;
    if (hlit > 286 || hdist > 30) return -EINVAL;
    memset(cll, 0, sizeof cll);
    for (int i = 0; i < hclen; i++) cll[order[i]] = (uint8_t)getbits(z, 3);
    if (huff_build(cl, cll, 19)) return -EINVAL;
    int n = 0, total = hlit + hdist;
    while (n < total) {
        int c = huff_decode(z, cl);
        if (c < 0 || z->over > 8) return -EINVAL;
        if (c < 16) { lens[n++] = (uint8_t)c; continue; }
        int rep, val = 0;
        if (c == 16) {
            if (!n) return -EINVAL;
            val = lens[n - 1];
            rep = 3 + (int)getbits(z, 2);
        } else if (c == 17) rep = 3 + (int)getbits(z, 3);
        else rep = 11 + (int)getbits(z, 7);
        if (n + rep > total) return -EINVAL;
        while (rep--) lens[n++] = (uint8_t)val;
    }
    if (!lens[256]) return -EINVAL;        /* no end-of-block code */
    if (huff_build(&z->lit, lens, hlit)) return -EINVAL;
    if (huff_build(&z->dist, lens + hlit, hdist)) return -EINVAL;
    return 0;
}

/* Inflate one raw deflate stream from z->in; leaves z->in after it (the bit
 * buffer's whole unused bytes are given back). */
static int deflate_stream(struct inf *z)
{
    int final, e;
    z->bits = 0;
    z->nbits = 0;
    z->over = 0;
    do {
        final = (int)getbits(z, 1);
        int type = (int)getbits(z, 2);
        if (type == 0) {
            /* stored: drop to a byte boundary, then LEN, NLEN */
            int drop = z->nbits & 7;
            z->bits >>= drop;
            z->nbits -= drop;
            uint32_t len = getbits(z, 16), nlen = getbits(z, 16);
            if ((len ^ 0xFFFF) != nlen) return -EINVAL;
            /* give the whole bytes still in the bit buffer back to the input */
            int back = (z->nbits >> 3) - z->over;
            if (back < 0) return -EINVAL;
            z->in -= back;
            z->bits = 0;
            z->nbits = 0;
            z->over = 0;
            if (len) {
                if ((size_t)(z->end - z->in) < len) return -EINVAL;
                if ((e = grow(z, z->len + len))) return e;
                memcpy(z->out + z->len, z->in, len);
                z->len += len;
                z->in += len;
            }
        } else if (type == 1) {
            if ((e = fixed_tables(z))) return e;
            if ((e = block_codes(z))) return e;
        } else if (type == 2) {
            if ((e = dynamic_tables(z))) return e;
            if ((e = block_codes(z))) return e;
        } else return -EINVAL;
        if (z->over > 8) return -EINVAL;
    } while (!final);
    /* return unused whole bytes of the bit buffer to the input */
    int back = z->nbits >> 3;
    back -= z->over;
    if (back < 0) return -EINVAL;           /* the stream ran past the input */
    z->in -= back;
    z->bits = 0;
    z->nbits = 0;
    return 0;
}

static int start(struct inf **zp, const void *in, size_t in_len, size_t max_out)
{
    struct inf *z = kzalloc(sizeof *z);
    if (!z) return -ENOMEM;
    z->in = in;
    z->end = (const uint8_t *)in + in_len;
    z->max = max_out;
    size_t c = in_len * 4 + 64;
    if (c > max_out) c = max_out;
    if (c > (64u << 20)) c = 64u << 20;
    z->out = kmalloc(c ? c : 1);
    if (!z->out) { kmfree(z); return -ENOMEM; }
    z->cap = c;
    *zp = z;
    return 0;
}

static int finish(struct inf *z, int e, void **out, size_t *out_len)
{
    if (e) {
        kmfree(z->out);
        *out = 0;
        *out_len = 0;
    } else {
        *out = z->out;
        *out_len = z->len;
    }
    kmfree(z);
    return e;
}

int inflate_raw(const void *in, size_t in_len, void **out, size_t *out_len, size_t max_out)
{
    struct inf *z;
    int e;
    *out = 0;
    *out_len = 0;
    if (!in_len) return -EINVAL;
    if ((e = start(&z, in, in_len, max_out))) return e;
    e = deflate_stream(z);
    return finish(z, e, out, out_len);
}

int inflate_zlib(const void *in, size_t in_len, void **out, size_t *out_len, size_t max_out)
{
    const uint8_t *p = in;
    struct inf *z;
    int e;
    *out = 0;
    *out_len = 0;
    if (in_len < 6) return -EINVAL;
    if ((p[0] & 15) != 8 || (p[0] >> 4) > 7 || ((p[0] << 8) | p[1]) % 31 || (p[1] & 0x20))
        return -EINVAL;
    if ((e = start(&z, p + 2, in_len - 2, max_out))) return e;
    e = deflate_stream(z);
    if (!e) {
        if (z->end - z->in < 4) e = -EINVAL;
        else if (get_be32(z->in) != adler32_update(1, z->out, z->len)) e = -EINVAL;
    }
    return finish(z, e, out, out_len);
}

int inflate_gzip(const void *in, size_t in_len, void **out, size_t *out_len, size_t max_out)
{
    const uint8_t *p = in, *end = p + in_len;
    struct inf *z;
    int e, members = 0;
    *out = 0;
    *out_len = 0;
    if (in_len < 18) return -EINVAL;
    if ((e = start(&z, p, in_len, max_out))) return e;
    while (z->in < end) {
        const uint8_t *h = z->in;
        size_t left = (size_t)(end - h);
        if (members && (left < 2 || h[0] != 0x1F || h[1] != 0x8B))
            break;                            /* trailing padding or garbage: ignored */
        if (left < 18 || h[0] != 0x1F || h[1] != 0x8B || h[2] != 8 || (h[3] & 0xE0)) { e = -EINVAL; break; }
        int flg = h[3];
        size_t pos = 10;
        if (flg & 4) {                        /* FEXTRA */
            if (pos + 2 > left) { e = -EINVAL; break; }
            pos += 2 + get_le16(h + pos);
        }
        if (flg & 8) { while (pos < left && h[pos]) pos++; pos++; }    /* FNAME */
        if (flg & 16) { while (pos < left && h[pos]) pos++; pos++; }   /* FCOMMENT */
        if (flg & 2) pos += 2;                                         /* FHCRC */
        if (pos >= left) { e = -EINVAL; break; }
        z->in = h + pos;
        size_t start_len = z->len;
        if ((e = deflate_stream(z))) break;
        if (end - z->in < 8) { e = -EINVAL; break; }
        uint32_t crc = crc32_update(0, z->out + start_len, z->len - start_len);
        if (get_le32(z->in) != crc || get_le32(z->in + 4) != (uint32_t)(z->len - start_len)) {
            e = -EINVAL;
            break;
        }
        z->in += 8;
        members++;
    }
    if (!e && !members) e = -EINVAL;
    return finish(z, e, out, out_len);
}

/* One gzip member at the start of in (Alpine's .apk and APKINDEX
 * are several members, and their signatures cover single members' bytes).
 * *used is set to the member's length in the input, trailer included. */
int inflate_gzip_one(const void *in, size_t in_len, void **out, size_t *out_len, size_t max_out, size_t *used)
{
    const uint8_t *h = in;
    struct inf *z;
    size_t pos = 10;
    int e, flg;
    *out = 0;
    *out_len = 0;
    *used = 0;
    if (in_len < 18 || h[0] != 0x1F || h[1] != 0x8B || h[2] != 8 || (h[3] & 0xE0)) return -EINVAL;
    flg = h[3];
    if (flg & 4) {                                                   /* FEXTRA */
        if (pos + 2 > in_len) return -EINVAL;
        pos += 2 + get_le16(h + pos);
    }
    if (flg & 8) { while (pos < in_len && h[pos]) pos++; pos++; }   /* FNAME */
    if (flg & 16) { while (pos < in_len && h[pos]) pos++; pos++; }  /* FCOMMENT */
    if (flg & 2) pos += 2;                                           /* FHCRC */
    if (pos >= in_len) return -EINVAL;
    if ((e = start(&z, h, in_len, max_out))) return e;
    z->in = h + pos;
    if (!(e = deflate_stream(z))) {
        if (z->end - z->in < 8) e = -EINVAL;
        else if (get_le32(z->in) != crc32_update(0, z->out, z->len) || get_le32(z->in + 4) != (uint32_t)z->len)
            e = -EINVAL;
        else *used = (size_t)(z->in + 8 - h);
    }
    return finish(z, e, out, out_len);
}

/* ---------------------------------------------------------------- checksums */
static uint32_t crc_table[256];
static volatile int crc_ready;

uint32_t crc32_update(uint32_t crc, const void *data, size_t n)
{
    const uint8_t *p = data;
    if (!__atomic_load_n(&crc_ready, __ATOMIC_ACQUIRE)) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            crc_table[i] = c;
        }
        __atomic_store_n(&crc_ready, 1, __ATOMIC_RELEASE);
    }
    crc = ~crc;
    while (n--) crc = crc_table[(crc ^ *p++) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

uint32_t adler32_update(uint32_t adler, const void *data, size_t n)
{
    const uint8_t *p = data;
    uint32_t a = adler & 0xFFFF, b = adler >> 16;
    while (n) {
        size_t k = n < 5552 ? n : 5552;
        n -= k;
        while (k--) { a += *p++; b += a; }
        a %= 65521;
        b %= 65521;
    }
    return (b << 16) | a;
}
