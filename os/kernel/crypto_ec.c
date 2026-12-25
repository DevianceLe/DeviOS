/* crypto_ec.c -- NIST P-256 and P-384: ECDSA signature verification
 * (FIPS 186-4 / SEC 1) and P-256 ECDH for TLS key shares.
 *
 * Field elements are Montgomery-form limb arrays (crypto_bn.c), points are
 * Jacobian (X, Y, Z) with Z = 0 for the point at infinity, a = -3.
 * Verification uses Shamir's trick for u1*G + u2*Q.  The ECDH scalar
 * multiplication is a Montgomery ladder with conditional swaps; the
 * general addition formula still branches on its special cases (a timing
 * leak of the top scalar bits at most, for ephemeral keys only).
 */
#include "crypto.h"

#define EC_LIMBS 6
typedef crypto_limb fel[EC_LIMBS];

static const uint8_t P256_P[32] = {
    0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
};
static const uint8_t P256_N[32] = {
    0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
    0xbc, 0xe6, 0xfa, 0xad, 0xa7, 0x17, 0x9e, 0x84, 0xf3, 0xb9, 0xca, 0xc2, 0xfc, 0x63, 0x25, 0x51,
};
static const uint8_t P256_B[32] = {
    0x5a, 0xc6, 0x35, 0xd8, 0xaa, 0x3a, 0x93, 0xe7, 0xb3, 0xeb, 0xbd, 0x55, 0x76, 0x98, 0x86, 0xbc,
    0x65, 0x1d, 0x06, 0xb0, 0xcc, 0x53, 0xb0, 0xf6, 0x3b, 0xce, 0x3c, 0x3e, 0x27, 0xd2, 0x60, 0x4b,
};
static const uint8_t P256_GX[32] = {
    0x6b, 0x17, 0xd1, 0xf2, 0xe1, 0x2c, 0x42, 0x47, 0xf8, 0xbc, 0xe6, 0xe5, 0x63, 0xa4, 0x40, 0xf2,
    0x77, 0x03, 0x7d, 0x81, 0x2d, 0xeb, 0x33, 0xa0, 0xf4, 0xa1, 0x39, 0x45, 0xd8, 0x98, 0xc2, 0x96,
};
static const uint8_t P256_GY[32] = {
    0x4f, 0xe3, 0x42, 0xe2, 0xfe, 0x1a, 0x7f, 0x9b, 0x8e, 0xe7, 0xeb, 0x4a, 0x7c, 0x0f, 0x9e, 0x16,
    0x2b, 0xce, 0x33, 0x57, 0x6b, 0x31, 0x5e, 0xce, 0xcb, 0xb6, 0x40, 0x68, 0x37, 0xbf, 0x51, 0xf5,
};
static const uint8_t P384_P[48] = {
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xfe,
    0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xff, 0xff, 0xff, 0xff,
};
static const uint8_t P384_N[48] = {
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xc7, 0x63, 0x4d, 0x81, 0xf4, 0x37, 0x2d, 0xdf,
    0x58, 0x1a, 0x0d, 0xb2, 0x48, 0xb0, 0xa7, 0x7a, 0xec, 0xec, 0x19, 0x6a, 0xcc, 0xc5, 0x29, 0x73,
};
static const uint8_t P384_B[48] = {
    0xb3, 0x31, 0x2f, 0xa7, 0xe2, 0x3e, 0xe7, 0xe4, 0x98, 0x8e, 0x05, 0x6b, 0xe3, 0xf8, 0x2d, 0x19,
    0x18, 0x1d, 0x9c, 0x6e, 0xfe, 0x81, 0x41, 0x12, 0x03, 0x14, 0x08, 0x8f, 0x50, 0x13, 0x87, 0x5a,
    0xc6, 0x56, 0x39, 0x8d, 0x8a, 0x2e, 0xd1, 0x9d, 0x2a, 0x85, 0xc8, 0xed, 0xd3, 0xec, 0x2a, 0xef,
};
static const uint8_t P384_GX[48] = {
    0xaa, 0x87, 0xca, 0x22, 0xbe, 0x8b, 0x05, 0x37, 0x8e, 0xb1, 0xc7, 0x1e, 0xf3, 0x20, 0xad, 0x74,
    0x6e, 0x1d, 0x3b, 0x62, 0x8b, 0xa7, 0x9b, 0x98, 0x59, 0xf7, 0x41, 0xe0, 0x82, 0x54, 0x2a, 0x38,
    0x55, 0x02, 0xf2, 0x5d, 0xbf, 0x55, 0x29, 0x6c, 0x3a, 0x54, 0x5e, 0x38, 0x72, 0x76, 0x0a, 0xb7,
};
static const uint8_t P384_GY[48] = {
    0x36, 0x17, 0xde, 0x4a, 0x96, 0x26, 0x2c, 0x6f, 0x5d, 0x9e, 0x98, 0xbf, 0x92, 0x92, 0xdc, 0x29,
    0xf8, 0xf4, 0x1d, 0xbd, 0x28, 0x9a, 0x14, 0x7c, 0xe9, 0xda, 0x31, 0x13, 0xb5, 0xf0, 0xb8, 0xc0,
    0x0a, 0x60, 0xb1, 0xce, 0x1d, 0x7e, 0x81, 0x9d, 0x7a, 0x43, 0x1d, 0x7c, 0x90, 0xea, 0x0e, 0x5f,
};

struct ec_params {
    int n, bytes;                     /* limbs, bytes per coordinate */
    const uint8_t *pb, *nb, *bb, *gxb, *gyb;
};
static const struct ec_params params[2] = {
    { 4, 32, P256_P, P256_N, P256_B, P256_GX, P256_GY },
    { 6, 48, P384_P, P384_N, P384_B, P384_GX, P384_GY },
};
struct ec_curve {                     /* filled on first use (in .bss) */
    int n, bytes;
    struct crypto_mont p, q;          /* the field and the group order */
    fel b, gx, gy, one;               /* Montgomery form */
    uint8_t pm2[48], qm2[48];         /* p-2, n-2 (exponents for inverses) */
    volatile int ready;
};
static struct ec_curve curves[2];
static kspinlock ec_lock = KSPINLOCK_INIT;

struct ec_point { fel x, y, z; };

static void fe_copy(const struct ec_curve *c, crypto_limb *r, const crypto_limb *a)
{
    for (int i = 0; i < c->n; i++)
        r[i] = a[i];
}

static void fe_zero(const struct ec_curve *c, crypto_limb *r)
{
    for (int i = 0; i < c->n; i++)
        r[i] = 0;
}

static void fe_add(const struct ec_curve *c, crypto_limb *r, const crypto_limb *a, const crypto_limb *b)
{
    crypto_limb carry = 0, t[EC_LIMBS], u[EC_LIMBS], borrow = 0;
    int n = c->n;
    for (int i = 0; i < n; i++) {
        crypto_limb s = a[i] + carry;
        carry = s < carry;
        s += b[i];
        carry |= s < b[i];
        t[i] = s;
    }
    for (int i = 0; i < n; i++) {
        crypto_limb ti = t[i], mi = c->p.m[i];
        u[i] = ti - mi - borrow;
        borrow = (ti < mi) | ((ti == mi) & borrow);
    }
    /* keep t only when there was no carry and t < p */
    {
        crypto_limb keep = (crypto_limb)0 - (borrow & (carry ^ 1));
        for (int i = 0; i < n; i++)
            r[i] = (t[i] & keep) | (u[i] & ~keep);
    }
}

static void fe_sub(const struct ec_curve *c, crypto_limb *r, const crypto_limb *a, const crypto_limb *b)
{
    crypto_limb borrow = 0, carry = 0, mask;
    int n = c->n;
    for (int i = 0; i < n; i++) {
        crypto_limb ai = a[i], bi = b[i];
        r[i] = ai - bi - borrow;
        borrow = (ai < bi) | ((ai == bi) & borrow);
    }
    mask = (crypto_limb)0 - borrow;            /* add p back after a borrow */
    for (int i = 0; i < n; i++) {
        crypto_limb pi = c->p.m[i] & mask, s = r[i] + carry;
        carry = s < carry;
        s += pi;
        carry |= s < pi;
        r[i] = s;
    }
}

static void fe_mul(const struct ec_curve *c, crypto_limb *r, const crypto_limb *a, const crypto_limb *b)
{
    crypto_mont_mul(&c->p, r, a, b);
}

static int fe_is_zero(const struct ec_curve *c, const crypto_limb *a)
{
    return crypto_bn_is_zero(a, c->n);
}

static void minus2(uint8_t *out, const uint8_t *in, int len)
{
    int borrow = 2;
    for (int i = len - 1; i >= 0; i--) {
        int v = in[i] - borrow;
        borrow = v < 0;
        out[i] = (uint8_t)(v + (borrow ? 256 : 0));
    }
}

static struct ec_curve *ec_get(int curve)
{
    struct ec_curve *c;
    if (curve != CRYPTO_EC_P256 && curve != CRYPTO_EC_P384)
        return 0;
    c = &curves[curve - 1];
    if (c->ready)
        return c;
    kspin_lock(&ec_lock);
    if (!c->ready) {
        const struct ec_params *pp = &params[curve - 1];
        fel t;
        c->n = pp->n;
        c->bytes = pp->bytes;
        crypto_mont_init(&c->p, pp->pb, c->bytes);
        crypto_mont_init(&c->q, pp->nb, c->bytes);
        crypto_bn_from_bytes(t, c->n, pp->bb, c->bytes);
        crypto_mont_mul(&c->p, c->b, t, c->p.rr);
        crypto_bn_from_bytes(t, c->n, pp->gxb, c->bytes);
        crypto_mont_mul(&c->p, c->gx, t, c->p.rr);
        crypto_bn_from_bytes(t, c->n, pp->gyb, c->bytes);
        crypto_mont_mul(&c->p, c->gy, t, c->p.rr);
        fe_zero(c, t);
        t[0] = 1;
        crypto_mont_mul(&c->p, c->one, t, c->p.rr);
        minus2(c->pm2, pp->pb, c->bytes);
        minus2(c->qm2, pp->nb, c->bytes);
        __atomic_store_n(&c->ready, 1, __ATOMIC_RELEASE);
    }
    kspin_unlock(&ec_lock);
    return c;
}

/* r = a^-1 in the field, both in Montgomery form */
static void fe_inv(const struct ec_curve *c, crypto_limb *r, const crypto_limb *a)
{
    fel t, one;
    fe_zero(c, one);
    one[0] = 1;
    crypto_mont_mul(&c->p, t, a, one);         /* out of Montgomery form */
    crypto_bn_modexp(&c->p, t, t, c->pm2, c->bytes);
    crypto_mont_mul(&c->p, r, t, c->p.rr);
}

static void pt_dbl(const struct ec_curve *c, struct ec_point *r, const struct ec_point *p)
{
    fel delta, gamma, beta, alpha, t1, t2, t3;
    fe_mul(c, delta, p->z, p->z);
    fe_mul(c, gamma, p->y, p->y);
    fe_mul(c, beta, p->x, gamma);
    fe_sub(c, t1, p->x, delta);
    fe_add(c, t2, p->x, delta);
    fe_mul(c, t3, t1, t2);
    fe_add(c, alpha, t3, t3);
    fe_add(c, alpha, alpha, t3);               /* alpha = 3(x-d)(x+d) */
    fe_add(c, t1, p->y, p->z);
    fe_mul(c, t1, t1, t1);
    fe_sub(c, t1, t1, gamma);
    fe_sub(c, r->z, t1, delta);                /* z3 = (y+z)^2 - g - d */
    fe_add(c, t2, beta, beta);
    fe_add(c, t2, t2, t2);                     /* 4 beta */
    fe_mul(c, t1, alpha, alpha);
    fe_add(c, t3, t2, t2);                     /* 8 beta */
    fe_sub(c, r->x, t1, t3);                   /* x3 = a^2 - 8 beta */
    fe_sub(c, t2, t2, r->x);
    fe_mul(c, t2, alpha, t2);
    fe_mul(c, t3, gamma, gamma);
    fe_add(c, t3, t3, t3);
    fe_add(c, t3, t3, t3);
    fe_add(c, t3, t3, t3);                     /* 8 gamma^2 */
    fe_sub(c, r->y, t2, t3);
}

static void pt_add(const struct ec_curve *c, struct ec_point *r, const struct ec_point *p, const struct ec_point *q)
{
    fel z1z1, z2z2, u1, u2, s1, s2, h, i, j, rr, v, t;
    if (fe_is_zero(c, p->z)) {
        *r = *q;
        return;
    }
    if (fe_is_zero(c, q->z)) {
        *r = *p;
        return;
    }
    fe_mul(c, z1z1, p->z, p->z);
    fe_mul(c, z2z2, q->z, q->z);
    fe_mul(c, u1, p->x, z2z2);
    fe_mul(c, u2, q->x, z1z1);
    fe_mul(c, s1, p->y, q->z);
    fe_mul(c, s1, s1, z2z2);
    fe_mul(c, s2, q->y, p->z);
    fe_mul(c, s2, s2, z1z1);
    fe_sub(c, h, u2, u1);
    fe_sub(c, rr, s2, s1);
    if (fe_is_zero(c, h)) {
        if (fe_is_zero(c, rr)) {
            pt_dbl(c, r, p);
        } else {
            fe_zero(c, r->x);
            fe_zero(c, r->y);
            fe_zero(c, r->z);
        }
        return;
    }
    fe_add(c, rr, rr, rr);
    fe_add(c, i, h, h);
    fe_mul(c, i, i, i);                        /* I = (2H)^2 */
    fe_mul(c, j, h, i);
    fe_mul(c, v, u1, i);
    fe_add(c, t, p->z, q->z);
    fe_mul(c, t, t, t);
    fe_sub(c, t, t, z1z1);
    fe_sub(c, t, t, z2z2);
    fe_mul(c, r->z, t, h);
    fe_mul(c, t, rr, rr);
    fe_sub(c, t, t, j);
    fe_sub(c, t, t, v);
    fe_sub(c, r->x, t, v);                     /* x3 = r^2 - J - 2V */
    fe_sub(c, t, v, r->x);
    fe_mul(c, t, rr, t);
    fe_mul(c, s1, s1, j);
    fe_add(c, s1, s1, s1);
    fe_sub(c, r->y, t, s1);
}

/* affine Montgomery-form coordinates on the curve? y^2 = x^3 - 3x + b */
static int on_curve(const struct ec_curve *c, const crypto_limb *x, const crypto_limb *y)
{
    fel l, r, t;
    fe_mul(c, l, y, y);
    fe_mul(c, r, x, x);
    fe_mul(c, r, r, x);
    fe_add(c, t, x, x);
    fe_add(c, t, t, x);
    fe_sub(c, r, r, t);
    fe_add(c, r, r, c->b);
    return crypto_bn_cmp(l, r, c->n) == 0;
}

/* parse 04||X||Y into a Jacobian point (Z = 1): 0 or -1 */
static int load_point(const struct ec_curve *c, struct ec_point *pt, const uint8_t *pub, size_t len)
{
    fel t;
    if (len != 1 + 2 * (size_t)c->bytes || pub[0] != 4)
        return -1;
    crypto_bn_from_bytes(t, c->n, pub + 1, c->bytes);
    if (crypto_bn_cmp(t, c->p.m, c->n) >= 0)
        return -1;
    crypto_mont_mul(&c->p, pt->x, t, c->p.rr);
    crypto_bn_from_bytes(t, c->n, pub + 1 + c->bytes, c->bytes);
    if (crypto_bn_cmp(t, c->p.m, c->n) >= 0)
        return -1;
    crypto_mont_mul(&c->p, pt->y, t, c->p.rr);
    fe_copy(c, pt->z, c->one);
    return on_curve(c, pt->x, pt->y) ? 0 : -1;
}

/* the affine X of p, normal form */
static int affine_x(const struct ec_curve *c, crypto_limb *x, const struct ec_point *p)
{
    fel zi, one;
    if (fe_is_zero(c, p->z))
        return -1;
    fe_inv(c, zi, p->z);
    fe_mul(c, zi, zi, zi);
    fe_mul(c, x, p->x, zi);
    fe_zero(c, one);
    one[0] = 1;
    fe_mul(c, x, x, one);
    return 0;
}

/* strict DER INTEGER, positive; returns bytes used or -1 */
static int der_uint(const uint8_t *p, size_t len, const uint8_t **v, size_t *vlen)
{
    size_t l;
    if (len < 2 || p[0] != 0x02 || (p[1] & 0x80))
        return -1;
    l = p[1];
    if (!l || l + 2 > len || (p[2] & 0x80))
        return -1;
    if (l > 1 && p[2] == 0 && !(p[3] & 0x80))
        return -1;                             /* not minimal */
    *v = p + 2;
    *vlen = l;
    return (int)(l + 2);
}

static int bit_at(const crypto_limb *a, int i)
{
    return (int)((a[i / 64] >> (i % 64)) & 1);
}

int crypto_ecdsa_verify(int curve, const uint8_t *pub, size_t publen,
                        const uint8_t *hash, size_t hlen, const uint8_t *sig, size_t slen)
{
    struct ec_curve *c = ec_get(curve);
    struct ec_point q, tab[4], acc;
    fel r, s, e, w, u1, u2, x;
    const uint8_t *rv, *sv;
    size_t rl, sl, seqlen, off;
    int k, n, bits;
    if (!c)
        return -EINVAL;
    n = c->n;
    if (load_point(c, &q, pub, publen))
        return -EINVAL;
    /* SEQUENCE { INTEGER r, INTEGER s } */
    if (slen < 2 || sig[0] != 0x30)
        return -1;
    if (sig[1] & 0x80) {
        if (sig[1] != 0x81 || slen < 3 || sig[2] < 0x80)
            return -1;
        seqlen = sig[2];
        off = 3;
    } else {
        seqlen = sig[1];
        off = 2;
    }
    if (off + seqlen != slen)
        return -1;
    k = der_uint(sig + off, slen - off, &rv, &rl);
    if (k < 0)
        return -1;
    off += (size_t)k;
    k = der_uint(sig + off, slen - off, &sv, &sl);
    if (k < 0 || off + (size_t)k != slen)
        return -1;
    if (crypto_bn_from_bytes(r, n, rv, rl) || crypto_bn_from_bytes(s, n, sv, sl))
        return -1;
    if (crypto_bn_is_zero(r, n) || crypto_bn_is_zero(s, n) ||
        crypto_bn_cmp(r, c->q.m, n) >= 0 || crypto_bn_cmp(s, c->q.m, n) >= 0)
        return -1;
    /* e = leftmost bits of the hash, reduced */
    crypto_bn_from_bytes(e, n, hash, hlen < (size_t)c->bytes ? hlen : (size_t)c->bytes);
    if (crypto_bn_cmp(e, c->q.m, n) >= 0) {
        crypto_limb borrow = 0;
        for (int i = 0; i < n; i++) {
            crypto_limb ei = e[i], mi = c->q.m[i];
            e[i] = ei - mi - borrow;
            borrow = (ei < mi) | ((ei == mi) & borrow);
        }
    }
    /* w = s^-1 mod n; u1 = e w, u2 = r w */
    crypto_bn_modexp(&c->q, w, s, c->qm2, c->bytes);
    crypto_mont_mul(&c->q, u1, e, w);
    crypto_mont_mul(&c->q, u1, u1, c->q.rr);
    crypto_mont_mul(&c->q, u2, r, w);
    crypto_mont_mul(&c->q, u2, u2, c->q.rr);
    /* Shamir: tab[1] = G, tab[2] = Q, tab[3] = G + Q */
    fe_copy(c, tab[1].x, c->gx);
    fe_copy(c, tab[1].y, c->gy);
    fe_copy(c, tab[1].z, c->one);
    tab[2] = q;
    pt_add(c, &tab[3], &tab[1], &tab[2]);
    fe_zero(c, acc.x);
    fe_zero(c, acc.y);
    fe_zero(c, acc.z);
    bits = 8 * c->bytes;
    for (int i = bits - 1; i >= 0; i--) {
        int idx = bit_at(u1, i) | (bit_at(u2, i) << 1);
        pt_dbl(c, &acc, &acc);
        if (idx)
            pt_add(c, &acc, &acc, &tab[idx]);
    }
    if (affine_x(c, x, &acc))
        return -1;
    if (crypto_bn_cmp(x, c->q.m, n) >= 0) {
        crypto_limb borrow = 0;
        for (int i = 0; i < n; i++) {
            crypto_limb xi = x[i], mi = c->q.m[i];
            x[i] = xi - mi - borrow;
            borrow = (xi < mi) | ((xi == mi) & borrow);
        }
    }
    return crypto_bn_cmp(x, r, n) == 0 ? 0 : -1;
}

#ifndef CRYPTO_CORE        /* the core only checks signatures (modtrust.c) */
static void pt_cswap(const struct ec_curve *c, struct ec_point *a, struct ec_point *b, crypto_limb bit)
{
    crypto_limb mask = (crypto_limb)0 - bit;
    for (int i = 0; i < c->n; i++) {
        crypto_limb t;
        t = (a->x[i] ^ b->x[i]) & mask; a->x[i] ^= t; b->x[i] ^= t;
        t = (a->y[i] ^ b->y[i]) & mask; a->y[i] ^= t; b->y[i] ^= t;
        t = (a->z[i] ^ b->z[i]) & mask; a->z[i] ^= t; b->z[i] ^= t;
    }
}

/* r = k * p with a ladder; k normal-form limbs < n */
static void pt_mul(const struct ec_curve *c, struct ec_point *r, const crypto_limb *k, const struct ec_point *p)
{
    struct ec_point r0, r1;
    crypto_limb swap = 0;
    fe_zero(c, r0.x);
    fe_zero(c, r0.y);
    fe_zero(c, r0.z);
    r1 = *p;
    for (int i = 8 * c->bytes - 1; i >= 0; i--) {
        crypto_limb bit = (crypto_limb)bit_at(k, i);
        swap ^= bit;
        pt_cswap(c, &r0, &r1, swap);
        swap = bit;
        pt_add(c, &r1, &r0, &r1);
        pt_dbl(c, &r0, &r0);
    }
    pt_cswap(c, &r0, &r1, swap);
    *r = r0;
    crypto_wipe(&r1, sizeof r1);
}

static int ec_scalar(const struct ec_curve *c, fel k, const uint8_t *priv)
{
    crypto_bn_from_bytes(k, c->n, priv, c->bytes);
    if (crypto_bn_is_zero(k, c->n) || crypto_bn_cmp(k, c->q.m, c->n) >= 0)
        return -1;
    return 0;
}

int crypto_p256_keygen(uint8_t pub[65], uint8_t priv[32])
{
    for (int tries = 0; tries < 8; tries++) {
        rng_bytes(priv, 32);
        if (!crypto_ec_pubkey(CRYPTO_EC_P256, pub, priv))
            return 0;
    }
    return -1;
}

int crypto_ec_pubkey(int curve, uint8_t *pub, const uint8_t *priv)
{
    struct ec_curve *c = ec_get(curve);
    struct ec_point g, r;
    fel k, x, y, zi, one;
    if (!c || ec_scalar(c, k, priv))
        return -1;
    fe_copy(c, g.x, c->gx);
    fe_copy(c, g.y, c->gy);
    fe_copy(c, g.z, c->one);
    pt_mul(c, &r, k, &g);
    crypto_wipe(k, sizeof k);
    if (fe_is_zero(c, r.z))
        return -1;
    fe_inv(c, zi, r.z);
    fe_zero(c, one);
    one[0] = 1;
    fe_mul(c, y, zi, zi);
    fe_mul(c, x, r.x, y);
    fe_mul(c, y, y, zi);
    fe_mul(c, y, r.y, y);
    fe_mul(c, x, x, one);
    fe_mul(c, y, y, one);
    pub[0] = 4;
    crypto_bn_to_bytes(x, c->n, pub + 1, c->bytes);
    crypto_bn_to_bytes(y, c->n, pub + 1 + c->bytes, c->bytes);
    return 0;
}

int crypto_ec_ecdh(int curve, uint8_t *shared, const uint8_t *priv, const uint8_t *peer, size_t plen)
{
    struct ec_curve *c = ec_get(curve);
    struct ec_point q, r;
    fel k, x;
    if (!c || load_point(c, &q, peer, plen) || ec_scalar(c, k, priv))
        return -1;
    pt_mul(c, &r, k, &q);
    crypto_wipe(k, sizeof k);
    if (affine_x(c, x, &r))
        return -1;
    crypto_bn_to_bytes(x, c->n, shared, c->bytes);
    crypto_wipe(x, sizeof x);
    return 0;
}
#endif
