/* dv_xz.c -- .xz streams with dvtar's own LZMA2/LZMA decoder.
 *
 * Written from the format: the .xz container (stream header and footer,
 * block headers, the index, padding, CRC32/CRC64/SHA-256 checks), LZMA2's
 * chunks (control byte, dictionary/state/property resets, uncompressed
 * chunks) and the LZMA range decoder and its models.  Filters: LZMA2, and
 * before it delta and x86 BCJ.
 *
 * The dictionary is a circular buffer (at least the block's dictionary size,
 * at least 1 MiB).  Each LZMA2 chunk's compressed bytes (at most 64 KiB) are
 * made contiguous in the input buffer, so the range decoder reads them through
 * a plain pointer; the buffer has slack after its end, and a symbol that runs
 * past the chunk's end is caught after it (corrupt data).  Decoded bytes go
 * out when the buffer wraps and at the end of a block. */
#include "dvtar.h"

/* the probability array */
#define P_ISMATCH  0                        /* [12 states][16 pos states] */
#define P_ISREP    (P_ISMATCH + 192)        /* [12] */
#define P_ISREPG0  (P_ISREP + 12)
#define P_ISREPG1  (P_ISREPG0 + 12)
#define P_ISREPG2  (P_ISREPG1 + 12)
#define P_ISREP0L  (P_ISREPG2 + 12)         /* [12][16] */
#define P_SLOT     (P_ISREP0L + 192)        /* [4 len states][64 slots] */
#define P_SPEC     (P_SLOT + 256)           /* distances of slots 4..13 */
#define P_ALIGN    (P_SPEC + 114)           /* [16] */
#define P_LEN      (P_ALIGN + 16)           /* match lengths: 514 */
#define P_REPLEN   (P_LEN + 514)            /* rep match lengths: 514 */
#define P_LIT      (P_REPLEN + 514)         /* [16 coders][0x300] */
#define P_TOTAL    (P_LIT + 16 * 0x300)
#define L_CHOICE   0
#define L_CHOICE2  1
#define L_LOW      2                        /* [16][8] */
#define L_MID      (2 + 128)                /* [16][8] */
#define L_HIGH     (2 + 256)                /* [256] */

#define FBUF       65536ul                  /* filter pieces */
#define DICT_MIN   (1ul << 20)
#define DICT_MAX   (1536ul << 20)

struct filt {
    int id;                                 /* 3 delta, 4 x86 */
    u32 dist;                               /* delta */
    u8 hist[256];
    u8 hpos;
    u32 x86_pos, x86_mask;                  /* x86 */
    u8 *buf;                                /* x86: bytes not yet filtered (FBUF + 8) */
    u64 have;
};

struct rec { u64 unpadded, unc; };

struct xz {
    struct inbuf *in;
    /* the dictionary */
    u8 *dict;
    u64 size, pos, start;                   /* buffer size; next byte; first byte not yet out */
    int wrapped;                            /* all of the buffer is history */
    u32 dictsz;                             /* the block's dictionary size */
    /* the range decoder (over one chunk) */
    u32 range, code;
    const u8 *ip, *iend;
    /* LZMA */
    u32 state, rep0, rep1, rep2, rep3, pend;
    u32 lc, lp, pb;
    u16 probs[P_TOTAL];
    /* the block */
    int check;                              /* 0, 1 CRC32, 4 CRC64, 10 SHA-256 */
    u32 c32;
    u64 c64;
    struct sha256 sha;
    u64 block_out;
    int nfilt;                              /* filters before LZMA2 */
    struct filt filt[3];
    u8 *fbuf;
    /* the stream's blocks, for the index */
    struct rec *recs;
    u64 nrec, caprec;
};

static _Noreturn void xz_bad(const char *what) { dv_fail("xz: ", what); }

static u32 le32(const u8 *p)
{
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

/* ------------------------------------------------------------------ */
/* the output: checks, the block's size, the sink */
static void xz_final(struct xz *z, const u8 *p, u64 n)
{
    if (z->check == 1) z->c32 = crc32_update(z->c32, p, n);
    else if (z->check == 4) z->c64 = crc64_update(z->c64, p, n);
    else if (z->check == 10) sha256_update(&z->sha, p, n);
    z->block_out += n;
    sink_write(p, n);
}

static int x86_ms(u32 b) { return b == 0 || b == 0xFF; }

/* the x86 BCJ filter (decoder): the bytes it is sure of; the rest (at most 4)
 * wait for more */
static u64 bcj_x86(struct filt *f, u8 *buf, u64 size)
{
    static const u8 allowed[8] = { 1, 1, 1, 0, 1, 0, 0, 0 };
    static const u8 bitnum[8] = { 0, 1, 2, 2, 3, 3, 3, 3 };
    u64 i, prev_pos = (u64)0 - 1;
    u32 prev_mask = f->x86_mask, src, dest, j;
    u32 b;
    if (size <= 4) return 0;
    size -= 4;
    for (i = 0; i < size; ++i) {
        if ((buf[i] & 0xFE) != 0xE8) continue;
        prev_pos = i - prev_pos;
        if (prev_pos > 3) {
            prev_mask = 0;
        } else {
            prev_mask = (prev_mask << (prev_pos - 1)) & 7;
            if (prev_mask != 0) {
                b = buf[i + 4 - bitnum[prev_mask]];
                if (!allowed[prev_mask] || x86_ms(b)) {
                    prev_pos = i;
                    prev_mask = (prev_mask << 1) | 1;
                    continue;
                }
            }
        }
        prev_pos = i;
        if (x86_ms(buf[i + 4])) {
            src = le32(buf + i + 1);
            for (;;) {
                dest = src - (f->x86_pos + (u32)i + 5);
                if (prev_mask == 0) break;
                j = (u32)bitnum[prev_mask] * 8;
                b = (dest >> (24 - j)) & 0xFF;
                if (!x86_ms(b)) break;
                src = dest ^ (((u32)1 << (32 - j)) - 1);
            }
            dest &= 0x01FFFFFF;
            dest |= (u32)0 - (dest & 0x01000000);
            buf[i + 1] = (u8)dest;
            buf[i + 2] = (u8)(dest >> 8);
            buf[i + 3] = (u8)(dest >> 16);
            buf[i + 4] = (u8)(dest >> 24);
            i += 4;
        } else {
            prev_mask = (prev_mask << 1) | 1;
        }
    }
    prev_pos = i - prev_pos;
    f->x86_mask = prev_pos > 3 ? 0 : prev_mask << (prev_pos - 1);
    f->x86_pos += (u32)i;
    return i;
}

/* filter k's input (p is writable); k < 0: the final output */
static void filt_out(struct xz *z, int k, u8 *p, u64 n)
{
    struct filt *f;
    if (k < 0) { xz_final(z, p, n); return; }
    f = &z->filt[k];
    if (f->id == 3) {
        u64 i;
        for (i = 0; i < n; i++) {
            p[i] = (u8)(p[i] + f->hist[(u8)(f->dist + f->hpos)]);
            f->hist[f->hpos] = p[i];
            f->hpos = (u8)(f->hpos - 1);
        }
        filt_out(z, k - 1, p, n);
        return;
    }
    while (n > 0) {
        u64 take = FBUF - f->have, done;
        if (take > n) take = n;
        dv_copy(f->buf + f->have, p, take);
        f->have += take;
        p += take;
        n -= take;
        done = bcj_x86(f, f->buf, f->have);
        if (done) {
            filt_out(z, k - 1, f->buf, done);
            dv_move(f->buf, f->buf + done, f->have - done);
            f->have -= done;
        }
    }
}

/* the end of a block: what the filters held back goes out as it is */
static void filt_end(struct xz *z)
{
    int k;
    for (k = z->nfilt - 1; k >= 0; k--) {
        struct filt *f = &z->filt[k];
        if (f->id == 4 && f->have) {
            u64 n = f->have;
            f->have = 0;
            filt_out(z, k - 1, f->buf, n);
        }
    }
}

/* the dictionary's new bytes go out; wrap at its end */
static void xz_flush(struct xz *z)
{
    u64 n = z->pos - z->start;
    if (n) {
        if (z->nfilt == 0) {
            xz_final(z, z->dict + z->start, n);
        } else {
            u64 off = 0;
            while (off < n) {
                u64 k = n - off;
                if (k > FBUF) k = FBUF;
                dv_copy(z->fbuf, z->dict + z->start + off, k);
                filt_out(z, z->nfilt - 1, z->fbuf, k);
                off += k;
            }
        }
    }
    z->start = z->pos;
    if (z->pos == z->size) {
        z->pos = 0;
        z->start = 0;
        z->wrapped = 1;
    }
}

/* ------------------------------------------------------------------ */
/* LZMA */
static void lz_reset(struct xz *z)
{
    u32 i, n = P_LIT + (0x300u << (z->lc + z->lp));
    for (i = 0; i < n; i++) z->probs[i] = 1024;
    z->state = 0;
    z->rep0 = z->rep1 = z->rep2 = z->rep3 = 0;
    z->pend = 0;
}

#define RC_NORM() if (range < 0x1000000u) { range <<= 8; code = (code << 8) | *ip++; }
#define RC_BIT(p, bit) do { u32 pv_ = *(p); u32 bd_ = (range >> 11) * pv_; \
        if (code < bd_) { range = bd_; *(p) = (u16)(pv_ + ((2048 - pv_) >> 5)); bit = 0; } \
        else { range -= bd_; code -= bd_; *(p) = (u16)(pv_ - (pv_ >> 5)); bit = 1; } \
        RC_NORM(); } while (0)
#define RC_TREE(p, nb, sym) do { u32 tb_; sym = 1; \
        do { RC_BIT((p) + sym, tb_); sym = (sym << 1) | tb_; } while (sym < (1u << (nb))); \
        sym -= 1u << (nb); } while (0)
#define LZ_LEN(base, len) do { u32 lb_; RC_BIT(pr + (base) + L_CHOICE, lb_); \
        if (!lb_) { RC_TREE(pr + (base) + L_LOW + (pst << 3), 3, len); len += 2; } \
        else { RC_BIT(pr + (base) + L_CHOICE2, lb_); \
            if (!lb_) { RC_TREE(pr + (base) + L_MID + (pst << 3), 3, len); len += 10; } \
            else { RC_TREE(pr + (base) + L_HIGH, 8, len); len += 18; } } } while (0)

/* decode until the dictionary position reaches lim; 0, or -1 for corrupt data */
static int lzma_run(struct xz *z, u64 lim)
{
    u16 *pr = z->probs;
    u8 *dict = z->dict;
    u64 pos = z->pos, size = z->size;
    int wrapped = z->wrapped;
    u32 range = z->range, code = z->code;
    const u8 *ip = z->ip, *iend = z->iend;
    u32 state = z->state, rep0 = z->rep0, rep1 = z->rep1, rep2 = z->rep2, rep3 = z->rep3;
    u32 len = z->pend;
    u32 pbmask = (1u << z->pb) - 1, lpmask = (1u << z->lp) - 1, lc = z->lc;
    u32 dictsz = z->dictsz;
    int err = 0;

    for (;;) {
        u32 b, pst;
        if (len > 0) {
            /* (the rest of) a match: len bytes from distance rep0 + 1 */
            u64 n = lim - pos, src;
            if (n > len) n = len;
            len -= (u32)n;
            src = pos > rep0 ? pos - rep0 - 1 : pos + size - rep0 - 1;
            if (src + n <= size) {
                u8 *d = dict + pos;
                const u8 *s = dict + src;
                pos += n;
                while (n-- > 0) *d++ = *s++;
            } else {
                while (n-- > 0) {
                    dict[pos++] = dict[src++];
                    if (src == size) src = 0;
                }
            }
        }
        if (pos >= lim) break;
        if (ip > iend) { err = 1; break; }
        pst = (u32)pos & pbmask;
        RC_BIT(pr + P_ISMATCH + (state << 4) + pst, b);
        if (!b) {
            /* a literal */
            u32 prev = pos ? dict[pos - 1] : (wrapped ? dict[size - 1] : 0);
            u16 *lp = pr + P_LIT + 0x300 * ((((u32)pos & lpmask) << lc) + (prev >> (8 - lc)));
            u32 sym = 1;
            if (state < 7) {
                do { RC_BIT(lp + sym, b); sym = (sym << 1) | b; } while (sym < 0x100);
            } else {
                u64 src = pos > rep0 ? pos - rep0 - 1 : pos + size - rep0 - 1;
                u32 mb = (u32)dict[src] << 1, off = 0x100, mbit;
                do {
                    mbit = mb & off;
                    mb <<= 1;
                    RC_BIT(lp + off + mbit + sym, b);
                    sym = (sym << 1) | b;
                    if (b) off = mbit; else off &= ~mbit;
                } while (sym < 0x100);
            }
            dict[pos++] = (u8)sym;
            state = state < 4 ? 0 : (state < 10 ? state - 3 : state - 6);
            continue;
        }
        RC_BIT(pr + P_ISREP + state, b);
        if (!b) {
            /* a match with a new distance */
            u32 ls, slot;
            state = state < 7 ? 7 : 10;
            rep3 = rep2;
            rep2 = rep1;
            rep1 = rep0;
            LZ_LEN(P_LEN, len);
            ls = len < 6 ? len - 2 : 3;
            RC_TREE(pr + P_SLOT + (ls << 6), 6, slot);
            if (slot < 4) {
                rep0 = slot;
            } else {
                u32 nb = (slot >> 1) - 1, s = 1, i;
                rep0 = (2 | (slot & 1)) << nb;
                if (slot < 14) {
                    u16 *sp = pr + P_SPEC + rep0 - slot - 1;
                    for (i = 0; i < nb; i++) {
                        RC_BIT(sp + s, b);
                        s = (s << 1) | b;
                        rep0 += b << i;
                    }
                } else {
                    u32 r = 0;
                    for (i = 0; i < nb - 4; i++) {
                        range >>= 1;
                        if (code >= range) { code -= range; r = (r << 1) | 1; }
                        else r <<= 1;
                        RC_NORM();
                    }
                    rep0 += r << 4;
                    for (i = 0; i < 4; i++) {
                        RC_BIT(pr + P_ALIGN + s, b);
                        s = (s << 1) | b;
                        rep0 += b << i;
                    }
                }
            }
        } else {
            RC_BIT(pr + P_ISREPG0 + state, b);
            if (!b) {
                RC_BIT(pr + P_ISREP0L + (state << 4) + pst, b);
                if (!b) {
                    /* one byte from distance rep0 + 1 */
                    u64 src;
                    if (wrapped ? rep0 >= size : rep0 >= pos) { err = 1; break; }
                    state = state < 7 ? 9 : 11;
                    src = pos > rep0 ? pos - rep0 - 1 : pos + size - rep0 - 1;
                    dict[pos] = dict[src];
                    pos++;
                    continue;
                }
            } else {
                u32 dist;
                RC_BIT(pr + P_ISREPG1 + state, b);
                if (!b) {
                    dist = rep1;
                } else {
                    RC_BIT(pr + P_ISREPG2 + state, b);
                    if (!b) {
                        dist = rep2;
                    } else {
                        dist = rep3;
                        rep3 = rep2;
                    }
                    rep2 = rep1;
                }
                rep1 = rep0;
                rep0 = dist;
            }
            state = state < 7 ? 8 : 11;
            LZ_LEN(P_REPLEN, len);
        }
        /* the distance must be inside the dictionary (0xFFFFFFFF, LZMA's
         * end marker, never is: LZMA2 has none) */
        if (rep0 >= dictsz || (wrapped ? rep0 >= size : rep0 >= pos)) { err = 1; break; }
    }
    z->pos = pos;
    z->range = range;
    z->code = code;
    z->ip = ip;
    z->state = state;
    z->rep0 = rep0;
    z->rep1 = rep1;
    z->rep2 = rep2;
    z->rep3 = rep3;
    z->pend = len;
    return err ? -1 : 0;
}

/* ------------------------------------------------------------------ */
/* LZMA2: one block's chunks */
static void xz_lzma2(struct xz *z)
{
    struct inbuf *in = z->in;
    int need_dict = 1, need_props = 1;
    for (;;) {
        int ctl = in_byte(in);
        if (ctl < 0) xz_bad("unexpected end of input");
        if (ctl == 0) break;
        if (ctl >= 0xE0 || ctl == 1) {
            need_props = 1;
            xz_flush(z);
            z->pos = 0;
            z->start = 0;
            z->wrapped = 0;
            need_dict = 0;
        } else if (need_dict) {
            xz_bad("LZMA2 data does not start with a dictionary reset");
        }
        if (ctl >= 0x80) {
            u64 unc, comp;
            const u8 *h;
            if (in_need(in, 4) < 4) xz_bad("unexpected end of input");
            h = in->buf + in->pos;
            unc = ((u64)(ctl & 0x1F) << 16) + ((u64)h[0] << 8) + h[1] + 1;
            comp = ((u64)h[2] << 8) + h[3] + 1;
            in->pos += 4;
            if (ctl >= 0xC0) {
                int d = in_byte(in);
                if (d < 0) xz_bad("unexpected end of input");
                if (d >= 9 * 5 * 5) xz_bad("bad LZMA properties");
                z->lc = (u32)(d % 9);
                d /= 9;
                z->lp = (u32)(d % 5);
                z->pb = (u32)(d / 5);
                if (z->lc + z->lp > 4) xz_bad("bad LZMA2 properties (lc + lp > 4)");
                need_props = 0;
                lz_reset(z);
            } else if (need_props) {
                xz_bad("LZMA2 chunk without properties");
            } else if (ctl >= 0xA0) {
                lz_reset(z);
            }
            if (in_need(in, comp) < comp) xz_bad("unexpected end of input");
            z->ip = in->buf + in->pos;
            z->iend = z->ip + comp;
            if (comp < 5 || z->ip[0] != 0) xz_bad("corrupt data (range coder start)");
            z->code = ((u32)z->ip[1] << 24) | ((u32)z->ip[2] << 16) | ((u32)z->ip[3] << 8) | z->ip[4];
            z->range = 0xFFFFFFFFu;
            z->ip += 5;
            while (unc > 0) {
                u64 room = z->size - z->pos, before = z->pos;
                u64 lim = z->pos + (unc < room ? unc : room);
                if (lzma_run(z, lim) < 0) xz_bad("corrupt data");
                unc -= z->pos - before;
                if (z->pos == z->size) xz_flush(z);
            }
            if (z->ip != z->iend || z->code != 0 || z->pend != 0) xz_bad("corrupt data (chunk end)");
            in->pos += comp;
        } else {
            u64 n;
            int hi, lo;
            if (ctl > 2) xz_bad("bad LZMA2 control byte");
            hi = in_byte(in);
            lo = in_byte(in);
            if (lo < 0) xz_bad("unexpected end of input");
            n = ((u64)hi << 8) + (u64)lo + 1;
            while (n > 0) {
                u64 k = z->size - z->pos, got;
                if (k > n) k = n;
                got = in_need(in, k);
                if (got == 0) xz_bad("unexpected end of input");
                if (got < k) k = got;
                dv_copy(z->dict + z->pos, in->buf + in->pos, k);
                in->pos += k;
                z->pos += k;
                n -= k;
                if (z->pos == z->size) xz_flush(z);
            }
        }
    }
}

/* ------------------------------------------------------------------ */
/* the container */
static u64 vli_buf(const u8 *p, u64 *i, u64 end)
{
    u64 v = 0;
    int k;
    for (k = 0; k < 9; k++) {
        u8 b;
        if (*i >= end) xz_bad("bad block header");
        b = p[(*i)++];
        v |= (u64)(b & 0x7F) << (7 * k);
        if (!(b & 0x80)) {
            if (b == 0 && k > 0) xz_bad("bad number encoding");
            return v;
        }
    }
    xz_bad("bad number encoding");
    return 0;
}

static u32 icrc;
static u64 isize;
static int xz_ibyte(struct xz *z)
{
    int c = in_byte(z->in);
    u8 b;
    if (c < 0) xz_bad("unexpected end of input in the index");
    b = (u8)c;
    icrc = crc32_update(icrc, &b, 1);
    isize++;
    return c;
}

static u64 vli_index(struct xz *z)
{
    u64 v = 0;
    int k;
    for (k = 0; k < 9; k++) {
        int b = xz_ibyte(z);
        v |= (u64)(b & 0x7F) << (7 * k);
        if (!(b & 0x80)) {
            if (b == 0 && k > 0) xz_bad("bad number encoding in the index");
            return v;
        }
    }
    xz_bad("bad number encoding in the index");
    return 0;
}

static u64 check_size(int check)
{
    if (check == 0) return 0;
    if (check == 1) return 4;
    if (check == 4) return 8;
    return 32;
}

static void xz_block(struct xz *z, u32 hs)
{
    struct inbuf *in = z->in;
    u64 hsize = ((u64)hs + 1) * 4, i, end, comp_hdr, unc_hdr, start, comp, csize, need;
    u32 dictsz = 0;
    const u8 *p;
    int flags, nf, f;
    if (in_need(in, hsize) < hsize) xz_bad("unexpected end of input in a block header");
    p = in->buf + in->pos;
    if (crc32_update(0, p, hsize - 4) != le32(p + hsize - 4)) xz_bad("block header CRC32 mismatch");
    flags = p[1];
    if (flags & 0x3C) xz_bad("unsupported block header flags");
    nf = (flags & 3) + 1;
    i = 2;
    end = hsize - 4;
    comp_hdr = unc_hdr = (u64)0 - 1;
    if (flags & 0x40) {
        comp_hdr = vli_buf(p, &i, end);
        if (comp_hdr == 0) xz_bad("bad compressed size");
    }
    if (flags & 0x80) unc_hdr = vli_buf(p, &i, end);
    z->nfilt = 0;
    for (f = 0; f < nf; f++) {
        u64 id = vli_buf(p, &i, end);
        u64 ps = vli_buf(p, &i, end);
        if (ps > end - i) xz_bad("bad filter properties");
        if (id == 0x21) {
            u32 d;
            if (f != nf - 1 || ps != 1) xz_bad("LZMA2 is not the last filter");
            d = p[i];
            if (d > 40) xz_bad("bad LZMA2 dictionary size");
            dictsz = d == 40 ? 0xFFFFFFFFu : (2u | (d & 1)) << (d / 2 + 11);
        } else if (f == nf - 1) {
            dv_failx("xz: the last filter is not LZMA2 but 0x", id);
        } else if (id == 3 || id == 4) {
            struct filt *ft = &z->filt[z->nfilt++];
            u32 k;
            ft->id = (int)id;
            if (id == 3) {
                if (ps != 1) xz_bad("bad delta filter properties");
                ft->dist = (u32)p[i] + 1;
                for (k = 0; k < 256; k++) ft->hist[k] = 0;
                ft->hpos = 0;
            } else {
                if (ps != 0 && ps != 4) xz_bad("bad x86 filter properties");
                ft->x86_pos = ps ? le32(p + i) : 0;
                ft->x86_mask = 0;
                ft->have = 0;
                if (!ft->buf) {
                    ft->buf = (u8 *)rt_alloc(FBUF + 16);
                    if (!ft->buf) dv_fail("out of memory", 0);
                }
            }
        } else {
            dv_failx("xz: unsupported filter (dvtar has LZMA2, delta, x86): 0x", id);
        }
        i += ps;
    }
    while (i < end) if (p[i++]) xz_bad("non-zero block header padding");
    in->pos += hsize;
    if (dictsz > DICT_MAX) xz_bad("dictionary too large (over 1536 MiB)");
    need = dictsz < DICT_MIN ? DICT_MIN : ((u64)dictsz + 4095) & ~4095ul;
    if (z->size < need) {
        z->dict = (u8 *)rt_alloc(need);
        if (!z->dict) dv_fail("out of memory for the xz dictionary", 0);
        z->size = need;
    }
    if (z->nfilt && !z->fbuf) {
        z->fbuf = (u8 *)rt_alloc(FBUF);
        if (!z->fbuf) dv_fail("out of memory", 0);
    }
    z->dictsz = dictsz;
    z->pos = z->start = 0;
    z->wrapped = 0;
    z->lc = z->lp = z->pb = 0;
    z->c32 = 0;
    z->c64 = 0;
    sha256_init(&z->sha);
    z->block_out = 0;
    start = in_offset(in);

    xz_lzma2(z);
    xz_flush(z);
    filt_end(z);

    comp = in_offset(in) - start;
    if (comp_hdr != (u64)0 - 1 && comp_hdr != comp) xz_bad("compressed size does not match the block header");
    if (unc_hdr != (u64)0 - 1 && unc_hdr != z->block_out) xz_bad("uncompressed size does not match the block header");
    for (i = comp; i & 3; i++) {
        int c = in_byte(in);
        if (c != 0) xz_bad(c < 0 ? "unexpected end of input" : "non-zero block padding");
    }
    csize = check_size(z->check);
    if (csize) {
        u8 want[32];
        int k;
        if (in_need(in, csize) < csize) xz_bad("unexpected end of input in a check");
        if (z->check == 1) {
            for (k = 0; k < 4; k++) want[k] = (u8)(z->c32 >> (8 * k));
        } else if (z->check == 4) {
            for (k = 0; k < 8; k++) want[k] = (u8)(z->c64 >> (8 * k));
        } else {
            sha256_final(&z->sha, want);
        }
        for (k = 0; k < (int)csize; k++)
            if (in->buf[in->pos + (u64)k] != want[k])
                xz_bad(z->check == 1 ? "CRC32 mismatch (corrupt data)" :
                       z->check == 4 ? "CRC64 mismatch (corrupt data)" : "SHA-256 mismatch (corrupt data)");
        in->pos += csize;
    }
    if (z->nrec == z->caprec) {
        u64 nc = z->caprec ? z->caprec * 2 : 64;
        struct rec *r = (struct rec *)rt_alloc(nc * sizeof(struct rec));
        if (!r) dv_fail("out of memory", 0);
        if (z->nrec) dv_copy(r, z->recs, z->nrec * sizeof(struct rec));
        z->recs = r;
        z->caprec = nc;
    }
    z->recs[z->nrec].unpadded = hsize + comp + csize;
    z->recs[z->nrec].unc = z->block_out;
    z->nrec++;
}

static void xz_stream(struct xz *z)
{
    struct inbuf *in = z->in;
    const u8 *p;
    u8 flags[2];
    u64 n, k;
    if (in_need(in, 12) < 12) xz_bad("not an xz file (too short)");
    p = in->buf + in->pos;
    if (p[0] != 0xFD || p[1] != '7' || p[2] != 'z' || p[3] != 'X' || p[4] != 'Z' || p[5] != 0)
        xz_bad("not an xz stream (bad magic)");
    if (crc32_update(0, p + 6, 2) != le32(p + 8)) xz_bad("stream header CRC32 mismatch");
    if (p[6] != 0 || (p[7] & 0xF0)) xz_bad("unsupported stream flags");
    z->check = p[7] & 0x0F;
    if (z->check != 0 && z->check != 1 && z->check != 4 && z->check != 10)
        dv_failx("xz: unsupported integrity check type 0x", (u64)z->check);
    flags[0] = p[6];
    flags[1] = p[7];
    in->pos += 12;
    z->nrec = 0;
    for (;;) {
        u32 hs;
        if (in_need(in, 1) < 1) xz_bad("unexpected end of input");
        hs = in->buf[in->pos];
        if (hs == 0) break;
        xz_block(z, hs);
    }
    /* the index */
    icrc = 0;
    isize = 0;
    xz_ibyte(z);
    n = vli_index(z);
    if (n != z->nrec) xz_bad("the index does not match the blocks (count)");
    for (k = 0; k < n; k++) {
        u64 unp = vli_index(z), unc = vli_index(z);
        if (unp != z->recs[k].unpadded || unc != z->recs[k].unc)
            xz_bad("the index does not match the blocks (sizes)");
    }
    while (isize & 3) if (xz_ibyte(z) != 0) xz_bad("non-zero index padding");
    if (in_need(in, 4) < 4) xz_bad("unexpected end of input in the index");
    if (le32(in->buf + in->pos) != icrc) xz_bad("index CRC32 mismatch");
    in->pos += 4;
    /* the footer */
    if (in_need(in, 12) < 12) xz_bad("unexpected end of input in the stream footer");
    p = in->buf + in->pos;
    if (crc32_update(0, p + 4, 6) != le32(p)) xz_bad("stream footer CRC32 mismatch");
    if (((u64)le32(p + 4) + 1) * 4 != isize + 4) xz_bad("the footer's index size does not match");
    if (p[8] != flags[0] || p[9] != flags[1]) xz_bad("the footer's flags differ from the header's");
    if (p[10] != 'Y' || p[11] != 'Z') xz_bad("bad stream footer magic");
    in->pos += 12;
}

void xz_decode(struct inbuf *in)
{
    struct xz *z = (struct xz *)rt_alloc(sizeof(struct xz));
    if (!z) dv_fail("out of memory", 0);
    z->in = in;
    for (;;) {
        xz_stream(z);
        /* stream padding (zeros, a multiple of 4), then another stream or the end */
        for (;;) {
            u64 got = in_need(in, 4);
            const u8 *p;
            if (got == 0) return;
            if (got < 4) xz_bad("bad stream padding");
            p = in->buf + in->pos;
            if (p[0] || p[1] || p[2] || p[3]) break;
            in->pos += 4;
        }
    }
}
