/* asn1.c -- a strict, bounds-checked DER reader for certificates.
 * Definite lengths only (short form or 1-4 length bytes), single-byte tags,
 * every read checked against the end of its enclosing element. */
#include "x509.h"

void asn1_init(struct asn1 *a, const uint8_t *p, size_t len)
{
    a->p = p;
    a->end = p + len;
}

#ifndef CRYPTO_CORE        /* certificates (x509.c) are the ring-3 programs'; the core reads one public key and signatures */
int asn1_left(const struct asn1 *a)
{
    return a->p < a->end ? (int)(a->end - a->p) : 0;
}

int asn1_peek(const struct asn1 *a)
{
    return a->p < a->end ? a->p[0] : -1;
}

#endif

int asn1_next(struct asn1 *a, int tag, struct asn1 *in, int *got,
              const uint8_t **tlv, size_t *tlvlen)
{
    const uint8_t *p = a->p;
    size_t avail, len;
    int t;
    if (p >= a->end)
        return -1;
    avail = (size_t)(a->end - p);
    if (avail < 2)
        return -1;
    t = p[0];
    if ((t & 0x1f) == 0x1f)                    /* high tag numbers: not in certificates */
        return -1;
    if (tag >= 0 && t != tag)
        return -1;
    if (p[1] < 0x80) {
        len = p[1];
        p += 2;
        avail -= 2;
    } else {
        int nb = p[1] & 0x7f;
        if (nb == 0 || nb > 4 || avail < 2 + (size_t)nb)
            return -1;                         /* indefinite or absurd */
        len = 0;
        for (int i = 0; i < nb; i++)
            len = len << 8 | p[2 + i];
        if (len < 0x80 || (nb > 1 && p[2] == 0))
            return -1;                         /* not the shortest form */
        p += 2 + nb;
        avail -= 2 + (size_t)nb;
    }
    if (len > avail)
        return -1;
    if (got)
        *got = t;
    if (in) {
        in->p = p;
        in->end = p + len;
    }
    if (tlv) {
        *tlv = a->p;
        *tlvlen = (size_t)(p + len - a->p);
    }
    a->p = p + len;
    return 0;
}

#ifndef CRYPTO_CORE
int asn1_skip_if(struct asn1 *a, int tag)
{
    if (asn1_peek(a) != tag)
        return 0;
    return asn1_next(a, tag, 0, 0, 0, 0) ? -1 : 1;
}

#endif

int asn1_oid_is(const struct asn1 *oid, const uint8_t *val, size_t len)
{
    return (size_t)(oid->end - oid->p) == len && !memcmp(oid->p, val, len);
}

#ifndef CRYPTO_CORE
int64_t asn1_days_from_civil(int y, int m, int d)
{
    /* days since 1970-01-01 (proleptic Gregorian), H. Hinnant's algorithm */
    int64_t yy = y - (m <= 2);
    int64_t era = (yy >= 0 ? yy : yy - 399) / 400;
    int64_t yoe = yy - era * 400;
    int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

static int digits(const uint8_t *p, int n, int *out)
{
    int v = 0;
    for (int i = 0; i < n; i++) {
        if (p[i] < '0' || p[i] > '9')
            return -1;
        v = v * 10 + (p[i] - '0');
    }
    *out = v;
    return 0;
}

int asn1_time(const struct asn1 *t, int tag, int64_t *out)
{
    const uint8_t *p = t->p;
    size_t len = (size_t)(t->end - t->p);
    int y, mo, d, h, mi, s;
    if (tag == ASN1_UTCTIME) {
        if (len != 13 || p[12] != 'Z' || digits(p, 2, &y))
            return -1;
        y += y < 50 ? 2000 : 1900;
        p += 2;
    } else if (tag == ASN1_GENTIME) {
        if (len != 15 || p[14] != 'Z' || digits(p, 4, &y))
            return -1;
        p += 4;
    } else {
        return -1;
    }
    if (digits(p, 2, &mo) || digits(p + 2, 2, &d) || digits(p + 4, 2, &h) ||
        digits(p + 6, 2, &mi) || digits(p + 8, 2, &s))
        return -1;
    if (mo < 1 || mo > 12 || d < 1 || d > 31 || h > 23 || mi > 59 || s > 60)
        return -1;
    *out = asn1_days_from_civil(y, mo, d) * 86400 + h * 3600 + mi * 60 + s;
    return 0;
}
#endif
