/* dv_gz.c -- gzip (RFC 1952) with dvtar's own inflate (RFC 1951).
 *
 * The output goes into a 1 MiB buffer that keeps the last 32 KiB as the
 * history for back references: when it fills, the new bytes go to
 * sink_write() (and into the CRC32 and the length), and the last 32 KiB move
 * to its start.  Huffman codes are decoded through a 10-bit table; longer
 * codes (rare) are decoded bit by bit from the code-length counts. */
#include "dvtar.h"

#define GZ_OUT   (1ul << 20)
#define GZ_HIST  32768ul
#define FASTBITS 10
#define FASTMASK ((1u << FASTBITS) - 1)

struct huff {
    u16 fast[1 << FASTBITS];        /* (symbol << 4) | length; 0: the code is longer than FASTBITS */
    u16 count[16];                  /* codes of each length */
    u16 sym[320];                   /* symbols ordered by (length, value) */
};

struct gz {
    struct inbuf *in;
    u64 bits;                       /* bit buffer: the next bit is bit 0 */
    int nbits;
    int fake;                       /* zero bytes added after the end of the input */
    u8 *out;
    u64 pos, done;                  /* out[0..pos): history + new; out[done..pos) not yet passed on */
    u32 crc;
    u64 size;
    struct huff lit, dist, clen;
};

static const u16 len_base[29] = {
    3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
    35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258 };
static const u8 len_extra[29] = {
    0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
    3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0 };
static const u16 dist_base[30] = {
    1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
    257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577 };
static const u8 dist_extra[30] = {
    0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
    7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13 };
static const u8 clen_order[19] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15 };

static _Noreturn void gz_bad(const char *what) { dv_fail("gzip: ", what); }

/* a canonical Huffman code from code lengths; 0, or -1 for a bad set.
 * Like zlib, an incomplete code is allowed only when it is one code of
 * length 1 (and never for the code-length code). */
static int huff_build(struct huff *h, const u8 *lens, int n, int is_clen)
{
    u16 offs[17];
    int len, s, left, maxlen = 0;
    u32 code;
    int idx;
    for (len = 0; len < 16; len++) h->count[len] = 0;
    for (s = 0; s < n; s++) h->count[lens[s]]++;
    for (len = 1; len < 16; len++) if (h->count[len]) maxlen = len;
    left = 1;
    for (len = 1; len < 16; len++) {
        left <<= 1;
        left -= h->count[len];
        if (left < 0) return -1;            /* over-subscribed */
    }
    if (left > 0 && maxlen != 0 && (is_clen || maxlen != 1)) return -1;   /* incomplete */
    offs[1] = 0;
    for (len = 1; len < 16; len++) offs[len + 1] = (u16)(offs[len] + h->count[len]);
    for (s = 0; s < n; s++) if (lens[s]) h->sym[offs[lens[s]]++] = (u16)s;
    for (s = 0; s < (1 << FASTBITS); s++) h->fast[s] = 0;
    code = 0;
    idx = 0;
    for (len = 1; len <= FASTBITS; len++) {
        int k;
        for (k = 0; k < h->count[len]; k++, idx++) {
            u32 rev = 0, c = code, r;
            int b;
            for (b = 0; b < len; b++) { rev = (rev << 1) | (c & 1); c >>= 1; }
            for (r = rev; r < (1u << FASTBITS); r += 1u << len)
                h->fast[r] = (u16)((h->sym[idx] << 4) | len);
            code++;
        }
        code <<= 1;
    }
    return 0;
}

/* a code longer than FASTBITS, from the low 15 bits of bits: the symbol and
 * its length, or -1 */
static int huff_slow(const struct huff *h, u64 bits, int *plen)
{
    int code = 0, first = 0, index = 0, len;
    for (len = 1; len < 16; len++) {
        int count = h->count[len];
        code |= (int)(bits & 1);
        bits >>= 1;
        if (code - count < first) {
            *plen = len;
            return h->sym[index + (code - first)];
        }
        index += count;
        first += count;
        first <<= 1;
        code <<= 1;
    }
    return -1;
}

/* the next input byte for the bit buffer; zeros (counted) after the end */
static int gz_slowbyte(struct gz *g)
{
    int c = in_byte(g->in);
    if (c >= 0) return c;
    if (++g->fake > 16) gz_bad("unexpected end of input");
    return 0;
}

/* the new bytes to the sink; keep the last 32 KiB as history */
static void gz_flush(struct gz *g, int move)
{
    u64 n = g->pos - g->done;
    if (n) {
        g->crc = crc32_update(g->crc, g->out + g->done, n);
        g->size += n;
        sink_write(g->out + g->done, n);
    }
    g->done = g->pos;
    if (move && g->pos > GZ_HIST) {
        dv_copy(g->out, g->out + g->pos - GZ_HIST, GZ_HIST);
        g->pos = GZ_HIST;
        g->done = GZ_HIST;
    }
}

/* bit-buffer access through locals (the hot loop keeps them in registers or
 * at least off the struct) */
#define LOAD()  do { bits = g->bits; nbits = g->nbits; ip = in->buf + in->pos; ie = in->buf + in->len; } while (0)
#define SAVE()  do { g->bits = bits; g->nbits = nbits; in->pos = (u64)(ip - in->buf); } while (0)
#define FILL()  while (nbits <= 56) { int c_; \
        if (ip < ie) c_ = *ip++; \
        else { in->pos = (u64)(ip - in->buf); c_ = gz_slowbyte(g); ip = in->buf + in->pos; ie = in->buf + in->len; } \
        bits |= (u64)c_ << nbits; nbits += 8; }
#define DROP(n) do { bits >>= (n); nbits -= (n); } while (0)

static u32 gz_getbits(struct gz *g, int n)
{
    struct inbuf *in = g->in;
    u64 bits;
    int nbits;
    const u8 *ip, *ie;
    u32 v;
    LOAD();
    FILL();
    v = (u32)(bits & ((1ul << n) - 1));
    DROP(n);
    SAVE();
    return v;
}

/* the dynamic block header: the literal/length and distance codes */
static void gz_dynamic(struct gz *g)
{
    u8 lens[320];
    int hlit = (int)gz_getbits(g, 5) + 257;
    int hdist = (int)gz_getbits(g, 5) + 1;
    int hclen = (int)gz_getbits(g, 4) + 4;
    int i, n;
    if (hlit > 286 || hdist > 30) gz_bad("bad dynamic block header");
    for (i = 0; i < 19; i++) lens[i] = 0;
    for (i = 0; i < hclen; i++) lens[clen_order[i]] = (u8)gz_getbits(g, 3);
    if (huff_build(&g->clen, lens, 19, 1) < 0) gz_bad("bad code-length code");
    n = 0;
    while (n < hlit + hdist) {
        struct inbuf *in = g->in;
        u64 bits;
        int nbits, sym, l, rep = 0;
        const u8 *ip, *ie;
        u32 e;
        LOAD();
        FILL();
        e = g->clen.fast[bits & FASTMASK];
        if (e) { sym = (int)(e >> 4); l = (int)(e & 15); }
        else { sym = huff_slow(&g->clen, bits, &l); if (sym < 0) gz_bad("bad code length"); }
        DROP(l);
        if (sym < 16) {
            lens[n++] = (u8)sym;
        } else {
            int val = 0;
            if (sym == 16) {
                if (n == 0) gz_bad("repeat with no previous length");
                val = lens[n - 1];
                rep = 3 + (int)(bits & 3); DROP(2);
            } else if (sym == 17) {
                rep = 3 + (int)(bits & 7); DROP(3);
            } else {
                rep = 11 + (int)(bits & 127); DROP(7);
            }
            if (n + rep > hlit + hdist) gz_bad("too many code lengths");
            while (rep-- > 0) lens[n++] = (u8)val;
        }
        SAVE();
    }
    if (lens[256] == 0) gz_bad("no end-of-block code");
    if (huff_build(&g->lit, lens, hlit, 0) < 0) gz_bad("bad literal/length code");
    if (huff_build(&g->dist, lens + hlit, hdist, 0) < 0) gz_bad("bad distance code");
}

static void gz_fixed(struct gz *g)
{
    u8 lens[320];
    int i;
    for (i = 0; i < 144; i++) lens[i] = 8;
    for (; i < 256; i++) lens[i] = 9;
    for (; i < 280; i++) lens[i] = 7;
    for (; i < 288; i++) lens[i] = 8;
    huff_build(&g->lit, lens, 288, 0);
    for (i = 0; i < 32; i++) lens[i] = 5;          /* 30 and 31 are invalid, but complete the code */
    huff_build(&g->dist, lens, 32, 0);
}

/* one Huffman-coded block, up to its end-of-block code */
static void gz_codes(struct gz *g)
{
    struct inbuf *in = g->in;
    u64 bits;
    int nbits;
    const u8 *ip, *ie;
    u8 *out = g->out;
    u64 pos = g->pos;
    const u16 *lfast = g->lit.fast, *dfast = g->dist.fast;
    LOAD();
    for (;;) {
        u32 e;
        int sym, l;
        u64 len, d;
        FILL();
        e = lfast[bits & FASTMASK];
        if (e) { sym = (int)(e >> 4); l = (int)(e & 15); }
        else { sym = huff_slow(&g->lit, bits, &l); if (sym < 0) gz_bad("bad literal/length code"); }
        DROP(l);
        if (pos >= GZ_OUT - 258) {
            g->pos = pos;
            gz_flush(g, 1);
            pos = g->pos;
        }
        if (sym < 256) {
            out[pos++] = (u8)sym;
            continue;
        }
        if (sym == 256) break;
        sym -= 257;
        if (sym >= 29) gz_bad("bad length symbol");
        l = len_extra[sym];
        len = len_base[sym] + (bits & ((1ul << l) - 1));
        DROP(l);
        e = dfast[bits & FASTMASK];
        if (e) { sym = (int)(e >> 4); l = (int)(e & 15); }
        else { sym = huff_slow(&g->dist, bits, &l); if (sym < 0) gz_bad("bad distance code"); }
        DROP(l);
        if (sym >= 30) gz_bad("bad distance symbol");
        l = dist_extra[sym];
        d = dist_base[sym] + (bits & ((1ul << l) - 1));
        DROP(l);
        if (d > pos) gz_bad("distance too far back");
        {
            u8 *dst = out + pos;
            const u8 *src = dst - d;
            pos += len;
            while (len-- > 0) *dst++ = *src++;
        }
    }
    g->pos = pos;
    SAVE();
}

/* a stored block */
static void gz_stored(struct gz *g)
{
    u32 len, nlen;
    g->bits >>= g->nbits & 7;
    g->nbits -= g->nbits & 7;
    len = gz_getbits(g, 16);
    nlen = gz_getbits(g, 16);
    if (len != (~nlen & 0xFFFF)) gz_bad("bad stored block length");
    while (len > 0) {
        if (g->pos >= GZ_OUT - 258) gz_flush(g, 1);
        if (g->nbits >= 8) {
            g->out[g->pos++] = (u8)g->bits;
            g->bits >>= 8;
            g->nbits -= 8;
            len--;
        } else {
            /* straight from the input */
            u64 room = GZ_OUT - 258 - g->pos, k = len, got;
            if (k > room) k = room;
            got = in_need(g->in, k > DV_IN_CAP ? DV_IN_CAP : k);
            if (got == 0) gz_bad("unexpected end of input");
            if (got < k) k = got;
            dv_copy(g->out + g->pos, g->in->buf + g->in->pos, k);
            g->in->pos += k;
            g->pos += k;
            len -= (u32)k;
        }
    }
}

static u32 hcrc;
static int gz_hbyte(struct inbuf *in)
{
    int c = in_byte(in);
    u8 b;
    if (c < 0) gz_bad("unexpected end of input in the header");
    b = (u8)c;
    hcrc = crc32_update(hcrc, &b, 1);
    return c;
}

/* one member: header, deflate data, trailer */
static void gz_member(struct gz *g)
{
    int flg, i, last;
    u32 crc, isize;
    hcrc = 0;
    if (gz_hbyte(g->in) != 0x1f || gz_hbyte(g->in) != 0x8b) gz_bad("not a gzip file");
    if (gz_hbyte(g->in) != 8) gz_bad("unknown compression method");
    flg = gz_hbyte(g->in);
    if (flg & 0xE0) gz_bad("reserved header flags set");
    for (i = 0; i < 6; i++) gz_hbyte(g->in);          /* mtime, xfl, os */
    if (flg & 4) {                                    /* FEXTRA */
        int xlen = gz_hbyte(g->in);
        xlen |= gz_hbyte(g->in) << 8;
        while (xlen-- > 0) gz_hbyte(g->in);
    }
    if (flg & 8) while (gz_hbyte(g->in) != 0) { }    /* FNAME */
    if (flg & 16) while (gz_hbyte(g->in) != 0) { }   /* FCOMMENT */
    if (flg & 2) {                                    /* FHCRC */
        u32 want = hcrc & 0xFFFF;
        int lo = in_byte(g->in), hi = in_byte(g->in);
        if (hi < 0) gz_bad("unexpected end of input in the header");
        if ((u32)(lo | (hi << 8)) != want) gz_bad("header CRC mismatch");
    }
    g->bits = 0;
    g->nbits = 0;
    g->fake = 0;
    g->crc = 0;
    g->size = 0;
    g->pos = 0;
    g->done = 0;
    do {
        u32 type;
        last = (int)gz_getbits(g, 1);
        type = gz_getbits(g, 2);
        if (type == 0) gz_stored(g);
        else if (type == 1) { gz_fixed(g); gz_codes(g); }
        else if (type == 2) { gz_dynamic(g); gz_codes(g); }
        else gz_bad("bad block type");
    } while (!last);
    gz_flush(g, 0);
    /* the trailer: from the bit buffer first, then the input */
    g->bits >>= g->nbits & 7;
    g->nbits -= g->nbits & 7;
    if (g->nbits < 8 * g->fake) gz_bad("unexpected end of input");
    crc = 0;
    isize = 0;
    for (i = 0; i < 8; i++) {
        int c;
        if (g->nbits > 8 * g->fake) {
            c = (int)(g->bits & 0xFF);
            g->bits >>= 8;
            g->nbits -= 8;
        } else {
            if (g->fake) gz_bad("unexpected end of input in the trailer");
            c = in_byte(g->in);
            if (c < 0) gz_bad("unexpected end of input in the trailer");
        }
        if (i < 4) crc |= (u32)c << (8 * i);
        else isize |= (u32)c << (8 * (i - 4));
    }
    if (g->nbits > 8 * g->fake) gz_bad("internal: bytes left in the bit buffer");
    if (crc != g->crc) gz_bad("CRC32 mismatch (corrupt data)");
    if (isize != (u32)g->size) gz_bad("length mismatch (corrupt data)");
}

void gz_decode(struct inbuf *in)
{
    struct gz *g = (struct gz *)rt_alloc(sizeof(struct gz));
    if (!g) dv_fail("out of memory", 0);
    g->in = in;
    g->out = (u8 *)rt_alloc(GZ_OUT);
    if (!g->out) dv_fail("out of memory", 0);
    for (;;) {
        int c;
        u64 got;
        gz_member(g);
        /* another member, zero padding, or the end */
        got = in_need(in, 2);
        if (got == 0) return;
        if (got == 2 && in->buf[in->pos] == 0x1f && in->buf[in->pos + 1] == 0x8b) continue;
        do c = in_byte(in); while (c == 0);
        if (c >= 0) gz_bad("trailing garbage after the compressed data");
        return;
    }
}
