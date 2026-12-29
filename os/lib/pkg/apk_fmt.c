/* apk_fmt.c -- Alpine's package formats (apk_fmt.h; docs/packages-alpine.md).  Everything here
 * reads data that came over the network: every length is checked, and a hostile file ends in
 * -EINVAL with a reason, never in a read outside the buffer. */
#include "apk_fmt.h"
#include "crypto.h"
#include "image.h"
#include "klib.h"

/* ================================================================ versions
 * apk-tools' order (after version.c of apk-tools 2): numbers separated by
 * dots (a component with leading zeros sorts lower), one letter, suffixes _alpha _beta _pre _rc
 * (before the release) and _cvs _svn _git _hg _p (after), each with an
 * optional number, then -r<N>. */
#define T_INVALID       (-1)
#define T_DIGIT_OR_ZERO 0
#define T_DIGIT         1
#define T_LETTER        2
#define T_SUFFIX        3
#define T_SUFFIX_NO     4
#define T_REVISION_NO   5
#define T_END           6

struct vblob { const char *p; size_t n; };

static void next_token(int *type, struct vblob *b)
{
    int n = T_INVALID;
    if (b->n == 0 || b->p[0] == 0) {
        n = T_END;
    } else if ((*type == T_DIGIT || *type == T_DIGIT_OR_ZERO) && k_islower(b->p[0])) {
        n = T_LETTER;
    } else if (*type == T_LETTER && k_isdigit(b->p[0])) {
        n = T_DIGIT;
    } else if (*type == T_SUFFIX && k_isdigit(b->p[0])) {
        n = T_SUFFIX_NO;
    } else {
        if (b->p[0] == '.') n = T_DIGIT_OR_ZERO;
        else if (b->p[0] == '_') n = T_SUFFIX;
        else if (b->p[0] == '-' && b->n > 1 && b->p[1] == 'r') { n = T_REVISION_NO; b->p++; b->n--; }
        b->p++;
        b->n--;
    }
    if (n < *type && !((n == T_DIGIT_OR_ZERO && *type == T_DIGIT) || (n == T_SUFFIX && *type == T_SUFFIX_NO) ||
                       (n == T_DIGIT && *type == T_LETTER)))
        n = T_INVALID;
    *type = n;
}

static long long get_token(int *type, struct vblob *b)
{
    static const char *const pre[4] = { "alpha", "beta", "pre", "rc" };
    static const char *const post[5] = { "cvs", "svn", "git", "hg", "p" };
    long long v = 0;
    int nt = T_INVALID, k;
    size_t i = 0, l = 0;
    if (b->n == 0) {
        *type = T_END;
        return 0;
    }
    switch (*type) {
    case T_DIGIT_OR_ZERO:
        if (b->p[0] == '0') {
            while (i < b->n && b->p[i] == '0') i++;
            if (i < b->n && k_isdigit(b->p[i])) {   /* "05": leading zeros sort lower ("1.05" < "1.5") */
                nt = T_DIGIT;
                v = -(long long)i;
            }                                       /* else a plain 0 */
            break;
        }
        /* fall through */
    case T_DIGIT:
    case T_SUFFIX_NO:
    case T_REVISION_NO:
        while (i < b->n && k_isdigit(b->p[i])) {
            if (v < 100000000000000000LL) v = v * 10 + (b->p[i] - '0');
            i++;
        }
        break;
    case T_LETTER:
        v = (unsigned char)b->p[i++];
        break;
    case T_SUFFIX:
        for (k = 0; k < 4; k++) {
            l = strlen(pre[k]);
            if (l <= b->n && !strncmp(pre[k], b->p, l)) break;
        }
        if (k < 4) { v = k - 4; i = l; break; }
        for (k = 0; k < 5; k++) {
            l = strlen(post[k]);
            if (l <= b->n && !strncmp(post[k], b->p, l)) break;
        }
        if (k < 5) { v = k; i = l; break; }
        *type = T_INVALID;
        return -1;
    default:
        *type = T_INVALID;
        return -1;
    }
    b->p += i;
    b->n -= i;
    if (b->n == 0 || b->p[0] == 0) *type = T_END;
    else if (nt != T_INVALID) *type = nt;
    else next_token(type, b);
    return v;
}

static int vcmp(const char *a, size_t an, const char *b, size_t bn, int fuzzy)
{
    struct vblob A, B;
    int at = T_DIGIT, bt = T_DIGIT, tt;
    long long av = 0, bv = 0;
    A.p = a; A.n = an;
    B.p = b; B.n = bn;
    while (at == bt && at != T_END && at != T_INVALID && av == bv) {
        av = get_token(&at, &A);
        bv = get_token(&bt, &B);
    }
    if (at == T_INVALID || bt == T_INVALID) return 2;
    if (av < bv) return -1;
    if (av > bv) return 1;
    if (at == bt) return 0;
    if (fuzzy && bt == T_END) return 0;     /* "~1.2" matches 1.2.x */
    tt = at;
    if (at == T_SUFFIX && get_token(&tt, &A) < 0) return -1;
    tt = bt;
    if (bt == T_SUFFIX && get_token(&tt, &B) < 0) return 1;
    if (at > bt) return -1;
    if (bt > at) return 1;
    return 0;
}

int apk_vercmp(const char *a, size_t an, const char *b, size_t bn)
{
    return vcmp(a, an, b, bn, 0);
}

int apk_ver_ok(const char *ver, size_t vn, int op, const char *want, size_t wn)
{
    int r;
    if (op == APK_OP_ANY) return 1;
    if (!ver || !vn) return 0;
    r = vcmp(ver, vn, want, wn, op & APK_OP_FUZZY);
    if (r == 2) return 0;
    if (r == 0) return (op & (APK_OP_EQ | APK_OP_FUZZY)) != 0;
    if (r < 0) return (op & APK_OP_LT) != 0;
    return (op & APK_OP_GT) != 0;
}

/* ============================================================ dependencies */
static int dep_sep(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }
static int dep_opc(char c) { return c == '<' || c == '>' || c == '=' || c == '~'; }

int apk_dep_next(const char **sp, const char *end, struct apk_dep *d)
{
    const char *s = *sp, *t, *q;
    while (s < end && *s && dep_sep(*s)) s++;
    if (s >= end || !*s) {
        *sp = s;
        return 0;
    }
    t = s;
    while (t < end && *t && !dep_sep(*t)) t++;
    *sp = t;
    memset(d, 0, sizeof *d);
    if (*s == '!') { d->conflict = 1; s++; }
    q = s;
    while (q < t && !dep_opc(*q)) q++;
    d->name = s;
    d->nlen = (size_t)(q - s);
    if (!d->nlen) return -EINVAL;
    if (q < t) {
        int op = 0;
        for (; q < t && dep_opc(*q); q++) {
            if (*q == '<') op |= APK_OP_LT;
            else if (*q == '>') op |= APK_OP_GT;
            else if (*q == '=') op |= APK_OP_EQ;
            else op |= APK_OP_FUZZY;
        }
        d->op = op;
        d->ver = q;
        d->vlen = (size_t)(t - q);
        if (!d->vlen) return -EINVAL;
    }
    return 1;
}

/* ================================================================== base64 */
static int b64v(int c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

long apk_b64dec(const char *s, size_t n, uint8_t *out, size_t cap)
{
    uint32_t acc = 0;
    int bits = 0;
    size_t o = 0, i;
    for (i = 0; i < n; i++) {
        int v;
        if (s[i] == '=') break;
        if (k_isspace((unsigned char)s[i])) continue;
        v = b64v((unsigned char)s[i]);
        if (v < 0) return -EINVAL;
        acc = acc << 6 | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (o >= cap) return -ENOSPC;
            out[o++] = (uint8_t)(acc >> bits);
        }
    }
    return (long)o;
}

/* ===================================================================== tar */
static uint64_t tar_num(const uint8_t *p, int n, int *bad)
{
    uint64_t v = 0;
    int i = 0;
    if (p[0] & 0x80) {                          /* GNU base-256 */
        if (p[0] != 0x80) { *bad = 1; return 0; }
        for (i = 1; i < n; i++) {
            if (v >> 55) { *bad = 1; return 0; }
            v = v << 8 | p[i];
        }
        return v;
    }
    while (i < n && p[i] == ' ') i++;
    for (; i < n && p[i] >= '0' && p[i] <= '7'; i++) {
        if (v >> 60) { *bad = 1; return 0; }
        v = v * 8 + (uint64_t)(p[i] - '0');
    }
    if (i < n && p[i] && p[i] != ' ') *bad = 1;
    return v;
}

static int tar_setstr(char *dst, const void *src, size_t n)
{
    if (n >= APK_PATH_MAX) return -ENAMETOOLONG;
    memcpy(dst, src, n);
    dst[n] = 0;
    return 0;
}

/* a PAX extended header: "LEN key=value\n" records */
static int tar_pax(const uint8_t *p, size_t n, struct apk_tent *e, int *hp, int *hl, int *hs, uint64_t *size)
{
    size_t off = 0;
    while (off < n) {
        size_t len = 0, i = off, k, v;
        while (i < n && k_isdigit(p[i]) && len < 100000) len = len * 10 + (size_t)(p[i++] - '0');
        if (i >= n || p[i] != ' ' || len < 5 || len > n - off || p[off + len - 1] != '\n') return -EINVAL;
        k = ++i;
        while (i < off + len - 1 && p[i] != '=') i++;
        if (i >= off + len - 1) return -EINVAL;
        v = i + 1;
        {
            size_t kl = i - k, vl = off + len - 1 - v;
            const char *key = (const char *)p + k;
            int bad = 0;
            if (kl == 4 && !memcmp(key, "path", 4)) {
                if (tar_setstr(e->name, p + v, vl)) return -ENAMETOOLONG;
                *hp = 1;
            } else if (kl == 8 && !memcmp(key, "linkpath", 8)) {
                if (tar_setstr(e->link, p + v, vl)) return -ENAMETOOLONG;
                *hl = 1;
            } else if (kl == 4 && !memcmp(key, "size", 4)) {
                uint64_t s = 0;
                size_t j;
                for (j = 0; j < vl; j++) {
                    if (!k_isdigit(p[v + j]) || s > (1ULL << 50)) { bad = 1; break; }
                    s = s * 10 + (uint64_t)(p[v + j] - '0');
                }
                if (bad || !vl) return -EINVAL;
                *size = s;
                *hs = 1;
            } else if (kl == 5 && !memcmp(key, "mtime", 5)) {
                uint64_t s = 0;
                size_t j;
                for (j = 0; j < vl && k_isdigit(p[v + j]) && s < (1ULL << 50); j++) s = s * 10 + (uint64_t)(p[v + j] - '0');
                e->mtime = s;
            } else if (kl == 23 && !memcmp(key, "APK-TOOLS.checksum.SHA1", 23)) {
                if (vl == 40) { memcpy(e->sha1, p + v, 40); e->sha1[40] = 0; }
            }
        }
        off += len;
    }
    return 0;
}

static int all_zero(const uint8_t *p, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++)
        if (p[i]) return 0;
    return 1;
}

int apk_tar_next(struct apk_tar *t, struct apk_tent *e)
{
    int have_path = 0, have_link = 0, have_size = 0, rc;
    uint64_t pax_size = 0;
    memset(e, 0, sizeof *e);
    for (;;) {
        const uint8_t *h;
        uint32_t sum = 0, want;
        uint64_t size, dsize;
        size_t dataoff, next, i;
        int bad = 0, type;
        if (t->off >= t->n || t->n - t->off < 512) return 0;
        h = t->p + t->off;
        if (all_zero(h, 512)) return 0;
        for (i = 0; i < 512; i++) sum += (i >= 148 && i < 156) ? ' ' : h[i];
        want = (uint32_t)tar_num(h + 148, 8, &bad);
        if (bad || sum != want) return -EINVAL;
        size = tar_num(h + 124, 12, &bad);
        if (bad) return -EINVAL;
        type = h[156] ? h[156] : '0';
        dsize = have_size ? pax_size : size;
        if (type >= '1' && type <= '6') dsize = 0;      /* links, devices, directories, FIFOs: no data */
        dataoff = t->off + 512;
        if (t->hdr_only && type != 'x' && type != 'g' && type != 'L' && type != 'K') {
            next = dataoff;                             /* streaming: the data follows elsewhere */
        } else {
            if (dsize > t->n - dataoff) return -EINVAL;
            next = dataoff + (size_t)((dsize + 511) & ~511ULL);
            if (next > t->n) next = t->n;               /* the last block of an unpadded tar */
        }
        if (type == 'x') {
            if ((rc = tar_pax(t->p + dataoff, (size_t)dsize, e, &have_path, &have_link, &have_size, &pax_size)))
                return rc;
            t->off = next;
            continue;
        }
        if (type == 'g') { t->off = next; continue; }   /* global PAX: nothing Alpine needs */
        if (type == 'L' || type == 'K') {
            size_t l = strnlen((const char *)t->p + dataoff, (size_t)dsize);
            if (tar_setstr(type == 'L' ? e->name : e->link, t->p + dataoff, l)) return -ENAMETOOLONG;
            if (type == 'L') have_path = 1; else have_link = 1;
            t->off = next;
            continue;
        }
        if (!have_path) {
            size_t pl = strnlen((const char *)h + 345, 155), nl = strnlen((const char *)h, 100);
            if (pl && !memcmp(h + 257, "ustar\0", 6)) {
                if (pl + 1 + nl >= APK_PATH_MAX) return -ENAMETOOLONG;
                memcpy(e->name, h + 345, pl);
                e->name[pl] = '/';
                memcpy(e->name + pl + 1, h, nl);
                e->name[pl + 1 + nl] = 0;
            } else if ((rc = tar_setstr(e->name, h, nl))) {
                return rc;
            }
        }
        if (!have_link && (rc = tar_setstr(e->link, h + 157, strnlen((const char *)h + 157, 100)))) return rc;
        while (e->name[0] == '.' && e->name[1] == '/') memmove(e->name, e->name + 2, strlen(e->name + 2) + 1);
        {
            size_t l = strlen(e->name);
            while (l > 1 && e->name[l - 1] == '/') e->name[--l] = 0;
        }
        e->type = type;
        e->mode = (uint32_t)tar_num(h + 100, 8, &bad) & 07777;
        e->uid = (uint32_t)tar_num(h + 108, 8, &bad);
        e->gid = (uint32_t)tar_num(h + 116, 8, &bad);
        if (!e->mtime) e->mtime = tar_num(h + 136, 12, &bad);
        if (bad) return -EINVAL;
        e->size = dsize;
        e->data = t->hdr_only ? 0 : t->p + dataoff;
        t->off = next;
        return 1;
    }
}

/* ======================================================== streaming gzip
 * The decoder of inflate.c, reading through a callback and writing through
 * a window: Firefox's package is 103 MB and unpacks to 278 MB, which never
 * has to be in memory at once. */
#define GZ_IN  65536
#define GZ_WIN 32768
#define GZ_OUT (4 * GZ_WIN)
#define GZ_FAST 9

struct ghuff {
    uint16_t fast[1 << GZ_FAST];
    uint16_t firstcode[17];
    int32_t maxcode[18];
    uint16_t firstsym[17];
    uint8_t size[288];
    uint16_t value[288];
};
struct gz {
    apk_rd_fn rd;
    void *rarg;
    apk_wr_fn wr;
    void *warg;
    uint8_t *in;
    size_t ip, in_n;
    int eof, over, err;
    uint64_t bits;
    int nbits;
    uint8_t *out;                       /* GZ_WIN of history, then new bytes */
    size_t olen, oflushed;
    uint64_t total;
    uint32_t crc;
    struct ghuff lit, dist;
};

static int gz_byte(struct gz *z)
{
    if (z->ip == z->in_n) {
        long r;
        if (z->eof) return -1;
        r = z->rd(z->rarg, z->in, GZ_IN);
        if (r <= 0) {
            if (r < 0) z->err = (int)r;
            z->eof = 1;
            return -1;
        }
        z->ip = 0;
        z->in_n = (size_t)r;
    }
    return z->in[z->ip++];
}

static void gz_refill(struct gz *z)
{
    while (z->nbits <= 56) {
        int b = gz_byte(z);
        if (b < 0) { b = 0; z->over++; }
        z->bits |= (uint64_t)b << z->nbits;
        z->nbits += 8;
    }
}

static uint32_t gz_bits(struct gz *z, int n)
{
    uint32_t v;
    if (z->nbits < n) gz_refill(z);
    v = (uint32_t)(z->bits & ((1ull << n) - 1));
    z->bits >>= n;
    z->nbits -= n;
    return v;
}

static int gz_rev(int v, int n)
{
    int r = 0;
    while (n--) { r = (r << 1) | (v & 1); v >>= 1; }
    return r;
}

static int gz_build(struct ghuff *h, const uint8_t *lens, int n)
{
    int count[17], next[17], code = 0, k = 0, i;
    memset(count, 0, sizeof count);
    memset(h->fast, 0, sizeof h->fast);
    for (i = 0; i < n; i++) count[lens[i]]++;
    count[0] = 0;
    for (i = 1; i < 16; i++) {
        next[i] = code;
        h->firstcode[i] = (uint16_t)code;
        h->firstsym[i] = (uint16_t)k;
        code += count[i];
        if (count[i] && code - 1 >= (1 << i)) return -EINVAL;
        h->maxcode[i] = code << (16 - i);
        code <<= 1;
        k += count[i];
    }
    h->maxcode[16] = 0x10000;
    h->maxcode[17] = 0x7FFFFFFF;
    for (i = 0; i < n; i++) {
        int sl = lens[i], c, j;
        if (!sl) continue;
        c = next[sl] - h->firstcode[sl] + h->firstsym[sl];
        h->size[c] = (uint8_t)sl;
        h->value[c] = (uint16_t)i;
        if (sl <= GZ_FAST)
            for (j = gz_rev(next[sl], sl); j < (1 << GZ_FAST); j += 1 << sl) h->fast[j] = (uint16_t)((sl << 9) | i);
        next[sl]++;
    }
    return 0;
}

static int gz_decode(struct gz *z, const struct ghuff *h)
{
    int f, k, sl, c;
    if (z->nbits < 16) gz_refill(z);
    f = h->fast[z->bits & ((1 << GZ_FAST) - 1)];
    if (f) {
        z->bits >>= f >> 9;
        z->nbits -= f >> 9;
        return f & 511;
    }
    k = gz_rev((int)(z->bits & 0xFFFF), 16);
    for (sl = GZ_FAST + 1; ; sl++)
        if (k < h->maxcode[sl]) break;
    if (sl >= 16) return -1;
    c = (k >> (16 - sl)) - h->firstcode[sl] + h->firstsym[sl];
    if (c < 0 || c >= 288 || h->size[c] != sl) return -1;
    z->bits >>= sl;
    z->nbits -= sl;
    return h->value[c];
}

/* hand the new bytes on, keep the last GZ_WIN as history */
static int gz_flush(struct gz *z, int all)
{
    int rc;
    if (!all && z->olen < GZ_WIN + GZ_OUT - 300) return 0;
    if (z->olen > z->oflushed) {
        z->crc = crc32_update(z->crc, z->out + z->oflushed, z->olen - z->oflushed);
        z->total += z->olen - z->oflushed;
        if ((rc = z->wr(z->warg, z->out + z->oflushed, z->olen - z->oflushed))) return rc;
    }
    if (z->olen > GZ_WIN) {
        memmove(z->out, z->out + z->olen - GZ_WIN, GZ_WIN);
        z->olen = GZ_WIN;
    }
    z->oflushed = z->olen;
    return 0;
}

static const uint16_t gz_lbase[29] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
                                       35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258 };
static const uint8_t gz_lextra[29] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
                                       3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0 };
static const uint16_t gz_dbase[30] = { 1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
                                       257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145,
                                       8193, 12289, 16385, 24577 };
static const uint8_t gz_dextra[30] = { 0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
                                       7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13 };

static int gz_codes(struct gz *z)
{
    for (;;) {
        int sym = gz_decode(z, &z->lit), ds, rc;
        size_t len, dist, i;
        if (sym < 0 || z->over > 8) return -EINVAL;
        if (sym < 256) {
            z->out[z->olen++] = (uint8_t)sym;
            if ((rc = gz_flush(z, 0))) return rc;
            continue;
        }
        if (sym == 256) return 0;
        sym -= 257;
        if (sym >= 29) return -EINVAL;
        len = gz_lbase[sym] + gz_bits(z, gz_lextra[sym]);
        ds = gz_decode(z, &z->dist);
        if (ds < 0 || ds >= 30) return -EINVAL;
        dist = gz_dbase[ds] + gz_bits(z, gz_dextra[ds]);
        if (dist > z->olen) return -EINVAL;
        {
            uint8_t *d = z->out + z->olen;
            const uint8_t *src = d - dist;
            if (dist >= len) memcpy(d, src, len);
            else for (i = 0; i < len; i++) d[i] = src[i];
        }
        z->olen += len;
        if ((rc = gz_flush(z, 0))) return rc;
    }
}

static int gz_tables(struct gz *z, int dynamic)
{
    static const uint8_t order[19] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15 };
    uint8_t lens[286 + 32], cll[19];
    int hlit, hdist, hclen, n = 0, total, i;
    if (!dynamic) {
        for (i = 0; i < 144; i++) lens[i] = 8;
        for (; i < 256; i++) lens[i] = 9;
        for (; i < 280; i++) lens[i] = 7;
        for (; i < 288; i++) lens[i] = 8;
        if (gz_build(&z->lit, lens, 288)) return -EINVAL;
        for (i = 0; i < 30; i++) lens[i] = 5;
        return gz_build(&z->dist, lens, 30) ? -EINVAL : 0;
    }
    hlit = (int)gz_bits(z, 5) + 257;
    hdist = (int)gz_bits(z, 5) + 1;
    hclen = (int)gz_bits(z, 4) + 4;
    if (hlit > 286 || hdist > 30) return -EINVAL;
    memset(cll, 0, sizeof cll);
    for (i = 0; i < hclen; i++) cll[order[i]] = (uint8_t)gz_bits(z, 3);
    if (gz_build(&z->dist, cll, 19)) return -EINVAL;
    total = hlit + hdist;
    while (n < total) {
        int c = gz_decode(z, &z->dist), rep, val = 0;
        if (c < 0 || z->over > 8) return -EINVAL;
        if (c < 16) { lens[n++] = (uint8_t)c; continue; }
        if (c == 16) {
            if (!n) return -EINVAL;
            val = lens[n - 1];
            rep = 3 + (int)gz_bits(z, 2);
        } else if (c == 17) rep = 3 + (int)gz_bits(z, 3);
        else rep = 11 + (int)gz_bits(z, 7);
        if (n + rep > total) return -EINVAL;
        while (rep--) lens[n++] = (uint8_t)val;
    }
    if (!lens[256]) return -EINVAL;
    if (gz_build(&z->lit, lens, hlit) || gz_build(&z->dist, lens + hlit, hdist)) return -EINVAL;
    return 0;
}

static int gz_member(struct gz *z)
{
    int b[10], flg, i, final, type, rc;
    for (i = 0; i < 10; i++) if ((b[i] = gz_byte(z)) < 0) return z->err ? z->err : -EINVAL;
    if (b[0] != 0x1F || b[1] != 0x8B || b[2] != 8 || (b[3] & 0xE0)) return -EINVAL;
    flg = b[3];
    if (flg & 4) {                                      /* FEXTRA */
        int lo = gz_byte(z), hi = gz_byte(z), xl;
        if (lo < 0 || hi < 0) return -EINVAL;
        for (xl = lo | hi << 8; xl > 0; xl--) if (gz_byte(z) < 0) return -EINVAL;
    }
    for (i = 8; i <= 16; i <<= 1)                       /* FNAME, FCOMMENT */
        if (flg & i) { int c; do c = gz_byte(z); while (c > 0); if (c < 0) return -EINVAL; }
    if (flg & 2) { gz_byte(z); if (gz_byte(z) < 0) return -EINVAL; }   /* FHCRC */
    do {
        final = (int)gz_bits(z, 1);
        type = (int)gz_bits(z, 2);
        if (type == 0) {
            uint32_t len, nlen;
            z->bits >>= z->nbits & 7;
            z->nbits -= z->nbits & 7;
            len = gz_bits(z, 16);
            nlen = gz_bits(z, 16);
            if ((len ^ 0xFFFF) != nlen) return -EINVAL;
            while (len--) {                             /* from the bit buffer first, then the input */
                z->out[z->olen++] = (uint8_t)gz_bits(z, 8);
                if ((rc = gz_flush(z, 0))) return rc;
            }
        } else if (type == 1 || type == 2) {
            if ((rc = gz_tables(z, type == 2)) || (rc = gz_codes(z))) return rc;
        } else return -EINVAL;
        if (z->over > 8) return -EINVAL;
    } while (!final);
    if ((rc = gz_flush(z, 1))) return rc;
    z->bits >>= z->nbits & 7;                           /* the trailer: CRC-32, ISIZE */
    z->nbits -= z->nbits & 7;
    {
        uint32_t crc = gz_bits(z, 16), isz;
        crc |= gz_bits(z, 16) << 16;
        isz = gz_bits(z, 16);
        isz |= gz_bits(z, 16) << 16;
        if (z->nbits < 8 * z->over) return -EINVAL;     /* the trailer ran past the input: cut short */
        if (crc != z->crc || isz != (uint32_t)z->total) return -EINVAL;
    }
    return 0;
}

int apk_gunzip(apk_rd_fn rd, void *rarg, apk_wr_fn wr, void *warg, uint64_t *out_len)
{
    struct gz *z = kzalloc(sizeof *z);
    int rc;
    if (out_len) *out_len = 0;
    if (!z) return -ENOMEM;
    z->rd = rd;
    z->rarg = rarg;
    z->wr = wr;
    z->warg = warg;
    z->in = kmalloc(GZ_IN);
    z->out = kmalloc(GZ_WIN + GZ_OUT + 512);
    if (!z->in || !z->out) rc = -ENOMEM;
    else rc = gz_member(z);
    if (!rc && z->err) rc = z->err;
    if (out_len) *out_len = z->total;
    kmfree(z->in);
    kmfree(z->out);
    kmfree(z);
    return rc;
}

/* ================================================ streaming tar entries */
#define TS_META_MAX 65536
#define TS_HDR  0
#define TS_META 1
#define TS_DATA 2
#define TS_PAD  3
#define TS_END  4

int apk_tars_init(struct apk_tars *s)
{
    s->meta = kmalloc(TS_META_MAX);
    s->e = kmalloc(sizeof *s->e);
    s->mlen = 0;
    s->want = 512;
    s->state = TS_HDR;
    s->done = 0;
    return s->meta && s->e ? 0 : -ENOMEM;
}

void apk_tars_free(struct apk_tars *s)
{
    kmfree(s->meta);
    kmfree(s->e);
    s->meta = 0;
    s->e = 0;
}

int apk_tars_feed(void *arg, const uint8_t *p, size_t n)
{
    struct apk_tars *s = arg;
    int rc;
    while (n) {
        if (s->state == TS_END) return 0;               /* past the end blocks: padding */
        if (s->state == TS_DATA || s->state == TS_PAD) {
            size_t k = n < s->left ? n : (size_t)s->left;
            if (s->state == TS_DATA && k && (rc = s->data(s->arg, p, k))) return rc;
            p += k;
            n -= k;
            s->left -= k;
            if (s->left) continue;
            if (s->state == TS_DATA) {
                if ((rc = s->end(s->arg, s->e))) return rc;
                s->state = TS_PAD;
                s->left = s->pad;
            } else {
                s->state = TS_HDR;
                s->want = s->mlen + 512;
            }
            continue;
        }
        /* TS_HDR / TS_META: collect into meta */
        {
            size_t k = s->want - s->mlen;
            if (k > n) k = n;
            memcpy(s->meta + s->mlen, p, k);
            s->mlen += k;
            p += k;
            n -= k;
            if (s->mlen < s->want) continue;
        }
        if (s->state == TS_META) {                      /* a PAX/long-name entry is whole */
            s->state = TS_HDR;
            s->want = s->mlen + 512;
            if (s->want > TS_META_MAX) return -EINVAL;
            continue;
        }
        {
            const uint8_t *h = s->meta + s->mlen - 512;
            int type = h[156], bad = 0;
            uint64_t sz;
            if (all_zero(h, 512)) { s->state = TS_END; continue; }
            sz = tar_num(h + 124, 12, &bad);
            if (bad) return -EINVAL;
            if (type == 'x' || type == 'g' || type == 'L' || type == 'K') {
                size_t padded = (size_t)((sz + 511) & ~511ULL);
                if (sz > TS_META_MAX || s->mlen + padded + 512 > TS_META_MAX) return -EINVAL;
                s->state = TS_META;
                s->want = s->mlen + padded;
                if (!padded) { s->state = TS_HDR; s->want = s->mlen + 512; }
                continue;
            }
            {
                struct apk_tar t;
                t.p = s->meta;
                t.n = s->mlen;
                t.off = 0;
                t.hdr_only = 1;
                rc = apk_tar_next(&t, s->e);
                if (rc != 1) return rc < 0 ? rc : -EINVAL;
            }
            s->mlen = 0;
            if ((rc = s->ent(s->arg, s->e))) return rc;
            s->left = s->e->size;
            s->pad = ((s->e->size + 511) & ~511ULL) - s->e->size;
            s->state = TS_DATA;
            if (!s->left) {
                if ((rc = s->end(s->arg, s->e))) return rc;
                s->state = TS_PAD;
                s->left = s->pad;
                if (!s->left) { s->state = TS_HDR; s->want = 512; }
            }
        }
    }
    return 0;
}

/* ====================================================== keys and signatures */
static int der_get(const uint8_t **p, const uint8_t *end, int tag, size_t *len)
{
    const uint8_t *q = *p;
    size_t l;
    if (end - q < 2 || q[0] != tag) return -1;
    l = q[1];
    q += 2;
    if (l & 0x80) {
        int k = (int)(l & 0x7f);
        if (k < 1 || k > 3 || end - q < k) return -1;
        l = 0;
        while (k--) l = l << 8 | *q++;
    }
    if ((size_t)(end - q) < l) return -1;
    *p = q;
    *len = l;
    return 0;
}

int apk_key_parse(struct apk_key *k, const char *name, const char *pem, size_t len)
{
    static const char B[] = "-----BEGIN PUBLIC KEY-----", E[] = "-----END PUBLIC KEY-----";
    static const uint8_t RSA_OID[11] = { 0x06, 0x09, 0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x01 };
    uint8_t der[1200];
    const char *b = 0, *e = 0;
    const uint8_t *p, *end, *alg_end;
    size_t i, l;
    long dn;
    memset(k, 0, sizeof *k);
    strlcpy(k->name, name, sizeof k->name);
    for (i = 0; i + sizeof B - 1 <= len; i++)
        if (!memcmp(pem + i, B, sizeof B - 1)) { b = pem + i + sizeof B - 1; break; }
    if (!b) return -EINVAL;
    for (i = (size_t)(b - pem); i + sizeof E - 1 <= len; i++)
        if (!memcmp(pem + i, E, sizeof E - 1)) { e = pem + i; break; }
    if (!e) return -EINVAL;
    dn = apk_b64dec(b, (size_t)(e - b), der, sizeof der);
    if (dn <= 0) return -EINVAL;
    p = der;
    end = der + dn;
    if (der_get(&p, end, 0x30, &l)) return -EINVAL;             /* SubjectPublicKeyInfo */
    end = p + l;
    if (der_get(&p, end, 0x30, &l)) return -EINVAL;             /* AlgorithmIdentifier */
    alg_end = p + l;
    if (l < sizeof RSA_OID || memcmp(p, RSA_OID, sizeof RSA_OID)) return -EINVAL;
    p = alg_end;
    if (der_get(&p, end, 0x03, &l) || l < 1 || *p != 0) return -EINVAL;   /* BIT STRING, no unused bits */
    p++;
    end = p + l - 1;
    if (der_get(&p, end, 0x30, &l)) return -EINVAL;             /* RSAPublicKey */
    end = p + l;
    if (der_get(&p, end, 0x02, &l)) return -EINVAL;             /* modulus */
    while (l && !*p) { p++; l--; }
    if (l < 256 || l > sizeof k->n) return -EINVAL;
    memcpy(k->n, p, l);
    k->nlen = l;
    p += l;
    if (der_get(&p, end, 0x02, &l)) return -EINVAL;             /* exponent */
    while (l && !*p) { p++; l--; }
    if (!l || l > sizeof k->e) return -EINVAL;
    memcpy(k->e, p, l);
    k->elen = l;
    return 0;
}

int apk_key_verify(const struct apk_key *k, int alg, const void *data, size_t n, const uint8_t *sig, size_t slen)
{
    const struct crypto_hash *h = alg == 256 ? &crypto_sha256_desc : alg == 1 ? &crypto_sha1_desc : 0;
    uint8_t hash[32];
    if (!h) return -EINVAL;
    crypto_hash(h, data, n, hash);
    return crypto_rsa_verify(k->n, k->nlen, k->e, k->elen, CRYPTO_RSA_PKCS1, h, hash, sig, slen);
}

/* ============================================================ signed files */
void apk_signed_free(struct apk_signed *s)
{
    kmfree(s->sigtar);
    kmfree(s->btar);
    memset(s, 0, sizeof *s);
}

int apk_split(const uint8_t *f, size_t n, size_t max_body, struct apk_signed *s, char *why, size_t wcap)
{
    struct apk_tar t;
    struct apk_tent *e;
    void *o;
    size_t ol, used1, used2;
    int rc;
    memset(s, 0, sizeof *s);
    if (n >= 4 && !memcmp(f, "ADB", 3)) {
        strlcpy(why, "apk v3 format (ADB), which DeviOS does not read yet", wcap);
        return -EINVAL;
    }
    if ((rc = inflate_gzip_one(f, n, &o, &ol, 1u << 20, &used1))) {
        strlcpy(why, "not a gzip file", wcap);
        return rc;
    }
    s->sigtar = o;
    s->sigtar_len = ol;
    e = kmalloc(sizeof *e);
    if (!e) { apk_signed_free(s); return -ENOMEM; }
    t.p = s->sigtar;
    t.n = s->sigtar_len;
    t.off = 0;
    t.hdr_only = 0;
    while ((rc = apk_tar_next(&t, e)) == 1) {
        int alg = 0;
        const char *key = 0;
        if (!strncmp(e->name, ".SIGN.RSA256.", 13)) { alg = 256; key = e->name + 13; }
        else if (!strncmp(e->name, ".SIGN.RSA.", 10)) { alg = 1; key = e->name + 10; }
        if (!alg || s->nsigs >= APK_SIGS_MAX || !e->size || e->size > 1024) continue;
        strlcpy(s->sigs[s->nsigs].key, key, sizeof s->sigs[0].key);
        s->sigs[s->nsigs].alg = alg;
        s->sigs[s->nsigs].sig = e->data;
        s->sigs[s->nsigs].slen = (size_t)e->size;
        s->nsigs++;
    }
    kmfree(e);
    if (rc < 0 || !s->nsigs) {
        strlcpy(why, rc < 0 ? "a broken signature member" : "not signed", wcap);
        apk_signed_free(s);
        return -EINVAL;
    }
    if (used1 >= n || (rc = inflate_gzip_one(f + used1, n - used1, &o, &ol, max_body, &used2))) {
        strlcpy(why, rc == -EFBIG ? "too large" : "a broken second member", wcap);
        apk_signed_free(s);
        return rc ? rc : -EINVAL;
    }
    s->body = f + used1;
    s->blen = used2;
    s->btar = o;
    s->btar_len = ol;
    s->data = f + used1 + used2;
    s->dlen = n - used1 - used2;
    return 0;
}

/* a key file answers to its own name, or to the end of the signer's name
 * after a '-': DeviOS's disks cap paths at 63 bytes, so Alpine's
 * alpine-devel@lists.alpinelinux.org-6165ee59.rsa.pub is kept as
 * /etc/apk/keys/6165ee59.rsa.pub (the RSA check is what trusts it) */
static int key_named(const char *file, const char *signer)
{
    size_t fl = strlen(file), sl = strlen(signer);
    if (!strcmp(file, signer)) return 1;
    return sl > fl && signer[sl - fl - 1] == '-' && !strcmp(signer + sl - fl, file);
}

int apk_signed_check(const struct apk_signed *s, const struct apk_key *keys, int nk, char *why, size_t wcap)
{
    int pass, i, j, known = 0;
    for (pass = 0; pass < 2; pass++) {
        int alg = pass ? 1 : 256;
        for (i = 0; i < s->nsigs; i++) {
            if (s->sigs[i].alg != alg) continue;
            for (j = 0; j < nk; j++) {
                if (!key_named(keys[j].name, s->sigs[i].key)) continue;
                known = 1;
                if (apk_key_verify(&keys[j], alg, s->body, s->blen, s->sigs[i].sig, s->sigs[i].slen) == 0) return i;
            }
        }
    }
    if (known) ksnprintf(why, wcap, "the signature by %s does not match", s->sigs[0].key);
    else ksnprintf(why, wcap, "signed by %s, a key DeviOS does not have", s->sigs[0].key);
    return -1;
}

/* ================================================================ .PKGINFO */
int apk_kv_next(const char **sp, const char *end, const char **k, size_t *kl, const char **v, size_t *vl)
{
    const char *s = *sp;
    while (s < end) {
        const char *nl = s, *eq, *a, *b;
        while (nl < end && *nl != '\n') nl++;
        *sp = nl < end ? nl + 1 : nl;
        a = s;
        while (a < nl && (*a == ' ' || *a == '\t')) a++;
        if (a == nl || *a == '#') { s = *sp; continue; }
        eq = a;
        while (eq < nl && *eq != '=') eq++;
        if (eq == nl) { s = *sp; continue; }
        b = eq;
        while (b > a && (b[-1] == ' ' || b[-1] == '\t')) b--;
        *k = a;
        *kl = (size_t)(b - a);
        a = eq + 1;
        while (a < nl && (*a == ' ' || *a == '\t')) a++;
        b = nl;
        while (b > a && (b[-1] == ' ' || b[-1] == '\t' || b[-1] == '\r')) b--;
        *v = a;
        *vl = (size_t)(b - a);
        return 1;
    }
    *sp = s;
    return 0;
}

/* ================================================================ APKINDEX */
static void pkg_blank(struct apk_pkg *p, int repo)
{
    static const char empty[1] = "";
    memset(p, 0, sizeof *p);
    p->name = p->ver = p->arch = p->desc = p->url = p->lic = p->origin = p->maint = p->commit = empty;
    p->deps = p->prov = p->iif = p->csum = empty;
    p->repo = repo;
}

int apk_index_parse(char *text, size_t n, int repo, struct apk_pkg **out)
{
    struct apk_pkg *v, cur;
    char *p = text, *end = text + n;
    size_t i;
    int cnt = 0, max = 1;
    *out = 0;
    for (i = 0; i + 2 < n; i++)
        if (text[i] == '\n' && text[i + 1] == 'P' && text[i + 2] == ':') max++;
    v = kmalloc((size_t)max * sizeof *v);
    if (!v) return -ENOMEM;
    pkg_blank(&cur, repo);
    while (p <= end) {
        char *nl = p;
        while (nl < end && *nl != '\n') nl++;
        if (nl == p) {                                  /* a blank line ends a record */
            if (cur.name[0] && cur.ver[0] && cnt < max) v[cnt++] = cur;
            pkg_blank(&cur, repo);
            if (nl == end) break;
            p = nl + 1;
            continue;
        }
        if (nl == end) break;                           /* an unterminated last line: dropped */
        *nl = 0;
        if (nl - p >= 2 && p[1] == ':') {
            char *s = p + 2;
            switch (p[0]) {
            case 'P': cur.name = s; break;
            case 'V': cur.ver = s; break;
            case 'A': cur.arch = s; break;
            case 'T': cur.desc = s; break;
            case 'U': cur.url = s; break;
            case 'L': cur.lic = s; break;
            case 'o': cur.origin = s; break;
            case 'm': cur.maint = s; break;
            case 'c': cur.commit = s; break;
            case 'D': cur.deps = s; break;
            case 'p': cur.prov = s; break;
            case 'i': cur.iif = s; break;
            case 'C': cur.csum = s; break;
            case 'S': cur.size = kstrtoull(s, 0, 10); break;
            case 'I': cur.isize = kstrtoull(s, 0, 10); break;
            case 't': cur.btime = kstrtoull(s, 0, 10); break;
            case 'k': cur.prio = (int)kstrtol(s, 0, 10); break;
            default: break;
            }
        }
        p = nl + 1;
    }
    if (cur.name[0] && cur.ver[0] && cnt < max) v[cnt++] = cur;
    *out = v;
    return cnt;
}
