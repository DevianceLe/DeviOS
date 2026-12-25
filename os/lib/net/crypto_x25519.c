/* crypto_x25519.c -- X25519 (RFC 7748).  Field elements mod 2^255-19 in
 * five 51-bit limbs, 64x64->128 products, the Montgomery ladder with
 * constant-time conditional swaps. */
#include "crypto.h"

typedef unsigned __int128 u128;
typedef uint64_t fe[5];
#define M51 0x7ffffffffffffULL

static void fe_frombytes(fe h, const uint8_t s[32])
{
    h[0] = get_le64(s) & M51;
    h[1] = (get_le64(s + 6) >> 3) & M51;
    h[2] = (get_le64(s + 12) >> 6) & M51;
    h[3] = (get_le64(s + 19) >> 1) & M51;
    h[4] = (get_le64(s + 24) >> 12) & M51;
}

static void fe_carry(fe t)
{
    t[1] += t[0] >> 51; t[0] &= M51;
    t[2] += t[1] >> 51; t[1] &= M51;
    t[3] += t[2] >> 51; t[2] &= M51;
    t[4] += t[3] >> 51; t[3] &= M51;
    t[0] += 19 * (t[4] >> 51); t[4] &= M51;
}

static void fe_tobytes(uint8_t s[32], const fe h)
{
    fe t;
    for (int i = 0; i < 5; i++)
        t[i] = h[i];
    fe_carry(t);
    fe_carry(t);
    /* now t < 2^255 + small; add 19 and carry, then subtract it back via
     * 2^255 offset so the result is fully reduced */
    t[0] += 19;
    fe_carry(t);
    t[0] += 0x8000000000000ULL - 19;
    t[1] += 0x8000000000000ULL - 1;
    t[2] += 0x8000000000000ULL - 1;
    t[3] += 0x8000000000000ULL - 1;
    t[4] += 0x8000000000000ULL - 1;
    t[1] += t[0] >> 51; t[0] &= M51;
    t[2] += t[1] >> 51; t[1] &= M51;
    t[3] += t[2] >> 51; t[2] &= M51;
    t[4] += t[3] >> 51; t[3] &= M51;
    t[4] &= M51;
    put_le64(s, t[0] | (t[1] << 51));
    put_le64(s + 8, (t[1] >> 13) | (t[2] << 38));
    put_le64(s + 16, (t[2] >> 26) | (t[3] << 25));
    put_le64(s + 24, (t[3] >> 39) | (t[4] << 12));
}

static inline void fe_add(fe h, const fe f, const fe g)
{
    for (int i = 0; i < 5; i++)
        h[i] = f[i] + g[i];
}

/* f - g + 4p, then carried (inputs carried: limbs < 2^52) */
static inline void fe_sub(fe h, const fe f, const fe g)
{
    h[0] = f[0] + 0x1fffffffffffb4ULL - g[0];
    h[1] = f[1] + 0x1ffffffffffffcULL - g[1];
    h[2] = f[2] + 0x1ffffffffffffcULL - g[2];
    h[3] = f[3] + 0x1ffffffffffffcULL - g[3];
    h[4] = f[4] + 0x1ffffffffffffcULL - g[4];
    fe_carry(h);
}

static void fe_mul(fe h, const fe f, const fe g)
{
    uint64_t f0 = f[0], f1 = f[1], f2 = f[2], f3 = f[3], f4 = f[4];
    uint64_t g0 = g[0], g1 = g[1], g2 = g[2], g3 = g[3], g4 = g[4];
    uint64_t g1_19 = 19 * g1, g2_19 = 19 * g2, g3_19 = 19 * g3, g4_19 = 19 * g4;
    u128 r0 = (u128)f0 * g0 + (u128)f1 * g4_19 + (u128)f2 * g3_19 + (u128)f3 * g2_19 + (u128)f4 * g1_19;
    u128 r1 = (u128)f0 * g1 + (u128)f1 * g0 + (u128)f2 * g4_19 + (u128)f3 * g3_19 + (u128)f4 * g2_19;
    u128 r2 = (u128)f0 * g2 + (u128)f1 * g1 + (u128)f2 * g0 + (u128)f3 * g4_19 + (u128)f4 * g3_19;
    u128 r3 = (u128)f0 * g3 + (u128)f1 * g2 + (u128)f2 * g1 + (u128)f3 * g0 + (u128)f4 * g4_19;
    u128 r4 = (u128)f0 * g4 + (u128)f1 * g3 + (u128)f2 * g2 + (u128)f3 * g1 + (u128)f4 * g0;
    uint64_t c;
    r1 += (uint64_t)(r0 >> 51); h[0] = (uint64_t)r0 & M51;
    r2 += (uint64_t)(r1 >> 51); h[1] = (uint64_t)r1 & M51;
    r3 += (uint64_t)(r2 >> 51); h[2] = (uint64_t)r2 & M51;
    r4 += (uint64_t)(r3 >> 51); h[3] = (uint64_t)r3 & M51;
    c = (uint64_t)(r4 >> 51); h[4] = (uint64_t)r4 & M51;
    h[0] += c * 19;
    h[1] += h[0] >> 51; h[0] &= M51;
}

static void fe_sq(fe h, const fe f)
{
    fe_mul(h, f, f);
}

static void fe_sqn(fe h, const fe f, int n)
{
    fe_sq(h, f);
    while (--n > 0)
        fe_sq(h, h);
}

static void fe_mul121665(fe h, const fe f)
{
    u128 r[5];
    uint64_t c = 0;
    for (int i = 0; i < 5; i++)
        r[i] = (u128)f[i] * 121665;
    for (int i = 0; i < 5; i++) {
        r[i] += c;
        c = (uint64_t)(r[i] >> 51);
        h[i] = (uint64_t)r[i] & M51;
    }
    h[0] += c * 19;
    h[1] += h[0] >> 51; h[0] &= M51;
}

static void fe_invert(fe out, const fe z)
{
    fe z2, z9, z11, z2_5_0, z2_10_0, z2_20_0, z2_50_0, z2_100_0, t;
    fe_sq(z2, z);
    fe_sqn(t, z2, 2);
    fe_mul(z9, t, z);
    fe_mul(z11, z9, z2);
    fe_sq(t, z11);
    fe_mul(z2_5_0, t, z9);
    fe_sqn(t, z2_5_0, 5);
    fe_mul(z2_10_0, t, z2_5_0);
    fe_sqn(t, z2_10_0, 10);
    fe_mul(z2_20_0, t, z2_10_0);
    fe_sqn(t, z2_20_0, 20);
    fe_mul(t, t, z2_20_0);
    fe_sqn(t, t, 10);
    fe_mul(z2_50_0, t, z2_10_0);
    fe_sqn(t, z2_50_0, 50);
    fe_mul(z2_100_0, t, z2_50_0);
    fe_sqn(t, z2_100_0, 100);
    fe_mul(t, t, z2_100_0);
    fe_sqn(t, t, 50);
    fe_mul(t, t, z2_50_0);
    fe_sqn(t, t, 5);
    fe_mul(out, t, z11);
}

static inline void fe_cswap(fe f, fe g, uint64_t b)
{
    uint64_t mask = (uint64_t)0 - b;
    for (int i = 0; i < 5; i++) {
        uint64_t x = (f[i] ^ g[i]) & mask;
        f[i] ^= x;
        g[i] ^= x;
    }
}

int crypto_x25519(uint8_t out[32], const uint8_t scalar[32], const uint8_t point[32])
{
    uint8_t k[32];
    fe x1, x2, z2, x3, z3, a, aa, b, bb, e, c, d, da, cb, t;
    uint64_t swap = 0;
    uint8_t acc = 0;
    memcpy(k, scalar, 32);
    k[0] &= 248;
    k[31] &= 127;
    k[31] |= 64;
    fe_frombytes(x1, point);
    memset(x2, 0, sizeof x2); x2[0] = 1;
    memset(z2, 0, sizeof z2);
    memcpy(x3, x1, sizeof x3);
    memset(z3, 0, sizeof z3); z3[0] = 1;
    for (int pos = 254; pos >= 0; pos--) {
        uint64_t bit = (k[pos >> 3] >> (pos & 7)) & 1;
        swap ^= bit;
        fe_cswap(x2, x3, swap);
        fe_cswap(z2, z3, swap);
        swap = bit;
        fe_add(a, x2, z2);
        fe_sq(aa, a);
        fe_sub(b, x2, z2);
        fe_sq(bb, b);
        fe_sub(e, aa, bb);
        fe_add(c, x3, z3);
        fe_sub(d, x3, z3);
        fe_mul(da, d, a);
        fe_mul(cb, c, b);
        fe_add(t, da, cb);
        fe_sq(x3, t);
        fe_sub(t, da, cb);
        fe_sq(t, t);
        fe_mul(z3, x1, t);
        fe_mul(x2, aa, bb);
        fe_mul121665(t, e);
        fe_add(t, aa, t);
        fe_mul(z2, e, t);
    }
    fe_cswap(x2, x3, swap);
    fe_cswap(z2, z3, swap);
    fe_invert(z2, z2);
    fe_mul(x2, x2, z2);
    fe_tobytes(out, x2);
    crypto_wipe(k, sizeof k);
    for (int i = 0; i < 32; i++)
        acc |= out[i];
    return acc ? 0 : -1;
}

void crypto_x25519_base(uint8_t out[32], const uint8_t scalar[32])
{
    static const uint8_t base[32] = { 9 };
    crypto_x25519(out, scalar, base);
}
