/* crypto_bn.c -- the big-integer core for signature verification:
 * Montgomery multiplication (CIOS) over 64-bit limbs, conversions, and a
 * left-to-right modular exponentiation.  RSA moduli up to 4096 bits, and the
 * P-256/P-384 fields and orders (crypto_ec.c). */
#include "crypto.h"

typedef unsigned __int128 u128;

int crypto_bn_from_bytes(crypto_limb *r, int n, const uint8_t *b, size_t len)
{
    for (int i = 0; i < n; i++)
        r[i] = 0;
    while (len && !*b) {
        b++;
        len--;
    }
    if (len > (size_t)n * 8)
        return -1;
    for (size_t i = 0; i < len; i++) {
        size_t bit = (len - 1 - i) * 8;
        r[bit / 64] |= (crypto_limb)b[i] << (bit % 64);
    }
    return 0;
}

void crypto_bn_to_bytes(const crypto_limb *a, int n, uint8_t *b, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        size_t bit = (len - 1 - i) * 8;
        b[i] = bit / 64 < (size_t)n ? (uint8_t)(a[bit / 64] >> (bit % 64)) : 0;
    }
}

int crypto_bn_cmp(const crypto_limb *a, const crypto_limb *b, int n)
{
    for (int i = n - 1; i >= 0; i--) {
        if (a[i] > b[i])
            return 1;
        if (a[i] < b[i])
            return -1;
    }
    return 0;
}

int crypto_bn_is_zero(const crypto_limb *a, int n)
{
    crypto_limb acc = 0;
    for (int i = 0; i < n; i++)
        acc |= a[i];
    return acc == 0;
}

/* r = a - b, returns the borrow */
static crypto_limb bn_sub(crypto_limb *r, const crypto_limb *a, const crypto_limb *b, int n)
{
    crypto_limb borrow = 0;
    for (int i = 0; i < n; i++) {
        crypto_limb ai = a[i], bi = b[i];
        crypto_limb d = ai - bi - borrow;
        borrow = (ai < bi) | ((ai == bi) & borrow);
        r[i] = d;
    }
    return borrow;
}

void crypto_mont_mul(const struct crypto_mont *M, crypto_limb *r, const crypto_limb *a, const crypto_limb *b)
{
    int n = M->n;
    crypto_limb t[CRYPTO_BN_MAX_LIMBS + 2], u[CRYPTO_BN_MAX_LIMBS];
    for (int i = 0; i < n + 2; i++)
        t[i] = 0;
    for (int i = 0; i < n; i++) {
        crypto_limb bi = b[i], c = 0, m;
        u128 s;
        for (int j = 0; j < n; j++) {
            s = (u128)a[j] * bi + t[j] + c;
            t[j] = (crypto_limb)s;
            c = (crypto_limb)(s >> 64);
        }
        s = (u128)t[n] + c;
        t[n] = (crypto_limb)s;
        t[n + 1] = (crypto_limb)(s >> 64);
        m = t[0] * M->m0inv;
        s = (u128)m * M->m[0] + t[0];
        c = (crypto_limb)(s >> 64);
        for (int j = 1; j < n; j++) {
            s = (u128)m * M->m[j] + t[j] + c;
            t[j - 1] = (crypto_limb)s;
            c = (crypto_limb)(s >> 64);
        }
        s = (u128)t[n] + c;
        t[n - 1] = (crypto_limb)s;
        t[n] = t[n + 1] + (crypto_limb)(s >> 64);
    }
    /* t < 2m: subtract m when t >= m (selected without a branch) */
    {
        crypto_limb borrow = bn_sub(u, t, M->m, n);
        crypto_limb keep = (crypto_limb)0 - (borrow & (t[n] == 0));   /* all ones: t < m */
        for (int i = 0; i < n; i++)
            r[i] = (t[i] & keep) | (u[i] & ~keep);
    }
}

int crypto_mont_init(struct crypto_mont *M, const uint8_t *m, size_t mlen)
{
    int n, bits;
    crypto_limb x;
    while (mlen && !*m) {
        m++;
        mlen--;
    }
    if (!mlen || mlen > CRYPTO_BN_MAX_LIMBS * 8 || !(m[mlen - 1] & 1))
        return -EINVAL;
    n = (int)((mlen + 7) / 8);
    M->n = n;
    crypto_bn_from_bytes(M->m, n, m, mlen);
    if (n == 1 && M->m[0] == 1)
        return -EINVAL;
    /* -m^-1 mod 2^64 by Newton's iteration (x = m is right to 3 bits) */
    x = M->m[0];
    for (int i = 0; i < 5; i++)
        x *= 2 - M->m[0] * x;
    M->m0inv = (crypto_limb)0 - x;
    /* R^2 mod m by doubling 1 a total of 128*n times */
    for (int i = 0; i < n; i++)
        M->rr[i] = 0;
    M->rr[0] = 1;
    bits = 128 * n;
    for (int k = 0; k < bits; k++) {
        crypto_limb top = M->rr[n - 1] >> 63, u[CRYPTO_BN_MAX_LIMBS];
        for (int i = n - 1; i > 0; i--)
            M->rr[i] = (M->rr[i] << 1) | (M->rr[i - 1] >> 63);
        M->rr[0] <<= 1;
        if (bn_sub(u, M->rr, M->m, n) == 0 || top) {
            for (int i = 0; i < n; i++)
                M->rr[i] = u[i];
        }
    }
    return 0;
}

void crypto_bn_modexp(const struct crypto_mont *M, crypto_limb *r, const crypto_limb *a,
                      const uint8_t *e, size_t elen)
{
    int n = M->n, started = 0;
    crypto_limb am[CRYPTO_BN_MAX_LIMBS], x[CRYPTO_BN_MAX_LIMBS], one[CRYPTO_BN_MAX_LIMBS];
    crypto_mont_mul(M, am, a, M->rr);          /* a * R */
    for (size_t i = 0; i < elen; i++)
        for (int b = 7; b >= 0; b--) {
            int bit = (e[i] >> b) & 1;
            if (started) {
                crypto_mont_mul(M, x, x, x);
                if (bit)
                    crypto_mont_mul(M, x, x, am);
            } else if (bit) {
                for (int k = 0; k < n; k++)
                    x[k] = am[k];
                started = 1;
            }
        }
    for (int k = 0; k < n; k++)
        one[k] = 0;
    one[0] = 1;
    if (!started) {                             /* e == 0 */
        for (int k = 0; k < n; k++)
            r[k] = one[k];
        return;
    }
    crypto_mont_mul(M, r, x, one);
}
