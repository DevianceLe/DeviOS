/* fpconst.c -- integer-only IEEE 754 binary32 / binary64 arithmetic for the
 * x86-64 compiler: floating constants (fp_parse) and constant folding.  The
 * API and the value representation are in fpconst.h.
 *
 * The compiler's own sources use no floating point (the bootstrap rule), so
 * this file works on bit patterns with 32- and 64-bit integers only: no float
 * or double types, no floating literals, no libc, no heap, no __int128.
 *
 * Algorithms:
 *  - pack() is the one rounding step.  It takes an exact m * 2^e plus a
 *    sticky flag (a nonzero part below m was dropped), normalizes m to bit
 *    63 and rounds once to nearest, ties to even, giving a normal, a
 *    subnormal, a zero or an infinity.  Every result goes through it.
 *  - add / sub: both significands get 10 (double) or 39 (float) guard bits;
 *    the smaller operand is shifted right to the larger one's exponent with
 *    a sticky bit, then they are added or subtracted.
 *  - mul: 64 x 64 -> 128-bit product of the significands; its top 64 bits
 *    and a sticky bit go to pack().
 *  - div: long division of the significands (normalized to 53 bits) in
 *    11-bit steps, 56 quotient bits; a nonzero remainder is the sticky bit.
 *  - fp_parse, decimal: the first MAXDIG significant digits become a big
 *    integer M (32-bit limbs); a dropped nonzero digit sets the sticky flag.
 *    767 digits decide any binary64 rounding boundary, so MAXDIG = 800 is
 *    exact.  With value = M * 10^E: for E >= 0, M * 5^E is formed and 2^E
 *    goes into the exponent; for E < 0, M is scaled by 2^s and divided by
 *    5^-E (Knuth's algorithm D) into a 62-63 bit quotient, the remainder
 *    giving the sticky bit.  pack() then rounds once, straight into the
 *    target format (no double rounding through binary64 for floats).  Values
 *    clearly beyond the range are cut short to infinity or zero first.
 *  - fp_parse, hexadecimal: exact; the first 61-64 bits of the digits plus a
 *    sticky bit go to pack().
 *  - NaNs follow SSE: a NaN operand (the first one if both are) is returned
 *    made quiet; an invalid operation with no NaN operand (inf - inf, 0 * inf,
 *    0 / 0, inf / inf) gives the default NaN with the sign bit set.
 *    fp_gcc_fold_nan() maps such results to what gcc's folding gives. */
#include "fpconst.h"

#define MAXDIG 800      /* significant decimal digits kept by fp_parse */
#define BIGW   100      /* 32-bit limbs per big integer (3200 bits; 2700 used) */

/* ---- format parameters and classification ---- */

static int mant_bits(int k)        { return k == FP_F32 ? 23 : 52; }
static int exp_bias(int k)         { return k == FP_F32 ? 127 : 1023; }
static int exp_max(int k)          { return k == FP_F32 ? 255 : 2047; }
static uint64_t sign_bit(int k)    { return k == FP_F32 ? (uint64_t)1 << 31 : (uint64_t)1 << 63; }
static uint64_t exp_mask(int k)    { return (uint64_t)exp_max(k) << mant_bits(k); }
static uint64_t frac_mask(int k)   { return ((uint64_t)1 << mant_bits(k)) - 1; }
static uint64_t quiet_bit(int k)   { return (uint64_t)1 << (mant_bits(k) - 1); }
static uint64_t trim(int k, uint64_t a) { return k == FP_F32 ? a & 0xffffffffu : a; }
static uint64_t default_nan(int k) { return sign_bit(k) | exp_mask(k) | quiet_bit(k); }

static int is_nan(int k, uint64_t a)  { return (a & ~sign_bit(k)) > exp_mask(k); }
static int is_inf(int k, uint64_t a)  { return (a & ~sign_bit(k)) == exp_mask(k); }
static int is_zero(int k, uint64_t a) { return (a & ~sign_bit(k)) == 0; }
static int is_neg(int k, uint64_t a)  { return (a & sign_bit(k)) != 0; }

int fp_isnan(int k, uint64_t a)  { return is_nan(k, trim(k, a)); }
int fp_isinf(int k, uint64_t a)  { return is_inf(k, trim(k, a)); }
int fp_iszero(int k, uint64_t a) { return is_zero(k, trim(k, a)); }

uint64_t fp_nan(int k) { return exp_mask(k) | quiet_bit(k); }
uint64_t fp_inf(int k) { return exp_mask(k); }

/* leading zero bits of x (64 for 0) */
static int clz64(uint64_t x)
{
    int n = 0;
    if (x == 0) return 64;
    if (!(x >> 32)) { n += 32; x <<= 32; }
    if (!(x >> 48)) { n += 16; x <<= 16; }
    if (!(x >> 56)) { n += 8;  x <<= 8; }
    if (!(x >> 60)) { n += 4;  x <<= 4; }
    if (!(x >> 62)) { n += 2;  x <<= 2; }
    if (!(x >> 63)) n += 1;
    return n;
}

/* the value (m + sticky * tiny) * 2^e, sign neg, rounded once into format k */
static uint64_t pack(int k, int neg, int64_t e, uint64_t m, int sticky)
{
    int mb = mant_bits(k), shift, lz;
    int64_t be;
    uint64_t s = neg ? sign_bit(k) : 0, kept, rem, half, bits;

    if (m == 0) return s;
    lz = clz64(m);
    m <<= lz;
    e -= lz;
    be = e + 63 + exp_bias(k);          /* biased exponent of the leading bit */
    if (be >= exp_max(k)) return s | exp_mask(k);
    shift = 63 - mb;                    /* bits below a normal's last place */
    if (be < 1) {                       /* subnormal: fewer places are kept */
        if (1 - be > 64 - shift) return s;  /* below half the least subnormal */
        shift += (int)(1 - be);
        be = 0;
    }
    if (shift == 64) {
        kept = 0;
        rem = m;
        half = (uint64_t)1 << 63;
    } else {
        kept = m >> shift;
        rem = m & (((uint64_t)1 << shift) - 1);
        half = (uint64_t)1 << (shift - 1);
    }
    if (rem > half || (rem == half && (sticky || (kept & 1)))) kept++;
    /* kept holds the hidden bit of a normal, so adding it to (be - 1) << mb
     * gives the exponent field; a carry out of the significand (or out of
     * the largest subnormal) bumps the exponent by itself */
    bits = (be > 0 ? (uint64_t)(be - 1) << mb : 0) + kept;
    if (bits >= exp_mask(k)) bits = exp_mask(k);
    return s | bits;
}

/* a finite nonzero a (format k) as m * 2^e, m < 2^(mant_bits + 1) */
static void unpack(int k, uint64_t a, uint64_t *m, int *e)
{
    int mb = mant_bits(k);
    int ef = (int)((a & exp_mask(k)) >> mb);

    *m = a & frac_mask(k);
    if (ef == 0) ef = 1;
    else *m |= (uint64_t)1 << mb;
    *e = ef - exp_bias(k) - mb;
}

/* the SSE result when a or b is a NaN: the first NaN, made quiet */
static uint64_t nan_pick(int k, uint64_t a, uint64_t b)
{
    return (is_nan(k, a) ? a : b) | quiet_bit(k);
}

/* ---- arithmetic ---- */

static uint64_t addsub(int k, uint64_t a, uint64_t b, int sub)
{
    uint64_t sb = sign_bit(k), ma, mb, t, sticky;
    int ea, eb, na, nb, d, g, ti;

    a = trim(k, a);
    b = trim(k, b);
    if (is_nan(k, a) || is_nan(k, b)) return nan_pick(k, a, b);
    if (sub) b ^= sb;
    na = is_neg(k, a);
    nb = is_neg(k, b);
    if (is_inf(k, a)) return is_inf(k, b) && na != nb ? default_nan(k) : a;
    if (is_inf(k, b)) return b;
    if (is_zero(k, a)) {
        if (is_zero(k, b)) return na && nb ? sb : 0;    /* -0 + -0 = -0 */
        return b;
    }
    if (is_zero(k, b)) return a;

    unpack(k, a, &ma, &ea);
    unpack(k, b, &mb, &eb);
    g = 62 - mant_bits(k);              /* guard bits: significands < 2^63 */
    ma <<= g;
    ea -= g;
    mb <<= g;
    eb -= g;
    if (ea < eb || (ea == eb && ma < mb)) {     /* make |a| >= |b| */
        t = ma; ma = mb; mb = t;
        ti = ea; ea = eb; eb = ti;
        ti = na; na = nb; nb = ti;
    }
    d = ea - eb;
    if (d >= 64) {
        sticky = 1;
        mb = 0;
    } else {
        sticky = (mb & (((uint64_t)1 << d) - 1)) != 0;
        mb >>= d;
    }
    if (na == nb) return pack(k, na, ea, ma + mb, (int)sticky);
    /* a - (mb + f) with 0 < f < 1 is (a - mb - 1) + (1 - f): borrow one,
     * keep the sticky bit.  Bits are only lost when d > g, so then the
     * difference is far from zero. */
    t = ma - mb - sticky;
    if (t == 0) return 0;               /* exact cancellation: +0 */
    return pack(k, na, ea, t, (int)sticky);
}

uint64_t fp_add(int k, uint64_t a, uint64_t b) { return addsub(k, a, b, 0); }
uint64_t fp_sub(int k, uint64_t a, uint64_t b) { return addsub(k, a, b, 1); }

uint64_t fp_neg(int k, uint64_t a) { return trim(k, a) ^ sign_bit(k); }

/* the 128-bit product a * b as hi:lo */
static void mul64(uint64_t a, uint64_t b, uint64_t *hi, uint64_t *lo)
{
    uint64_t a0 = a & 0xffffffffu, a1 = a >> 32, b0 = b & 0xffffffffu, b1 = b >> 32;
    uint64_t p00 = a0 * b0, p01 = a0 * b1, p10 = a1 * b0, p11 = a1 * b1;
    uint64_t mid = (p00 >> 32) + (p01 & 0xffffffffu) + (p10 & 0xffffffffu);

    *lo = (mid << 32) | (p00 & 0xffffffffu);
    *hi = p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32);
}

uint64_t fp_mul(int k, uint64_t a, uint64_t b)
{
    uint64_t ma, mb, hi, lo, top;
    int ea, eb, neg, lz;

    a = trim(k, a);
    b = trim(k, b);
    if (is_nan(k, a) || is_nan(k, b)) return nan_pick(k, a, b);
    neg = is_neg(k, a) != is_neg(k, b);
    if (is_inf(k, a) || is_inf(k, b)) {
        if (is_zero(k, a) || is_zero(k, b)) return default_nan(k);
        return (neg ? sign_bit(k) : 0) | exp_mask(k);
    }
    if (is_zero(k, a) || is_zero(k, b)) return neg ? sign_bit(k) : 0;
    unpack(k, a, &ma, &ea);
    unpack(k, b, &mb, &eb);
    mul64(ma, mb, &hi, &lo);
    if (hi == 0) return pack(k, neg, (int64_t)ea + eb, lo, 0);
    lz = clz64(hi);
    top = lz ? (hi << lz) | (lo >> (64 - lz)) : hi;
    return pack(k, neg, (int64_t)ea + eb + 64 - lz, top, (lo << lz) != 0);
}

uint64_t fp_div(int k, uint64_t a, uint64_t b)
{
    uint64_t ma, mb, q, r;
    int ea, eb, neg, i, sh;

    a = trim(k, a);
    b = trim(k, b);
    if (is_nan(k, a) || is_nan(k, b)) return nan_pick(k, a, b);
    neg = is_neg(k, a) != is_neg(k, b);
    if (is_inf(k, a)) {
        if (is_inf(k, b)) return default_nan(k);
        return (neg ? sign_bit(k) : 0) | exp_mask(k);
    }
    if (is_inf(k, b)) return neg ? sign_bit(k) : 0;
    if (is_zero(k, b)) {
        if (is_zero(k, a)) return default_nan(k);
        return (neg ? sign_bit(k) : 0) | exp_mask(k);
    }
    if (is_zero(k, a)) return neg ? sign_bit(k) : 0;
    unpack(k, a, &ma, &ea);
    unpack(k, b, &mb, &eb);
    sh = clz64(ma) - 11;                /* both to 53 bits: [2^52, 2^53) */
    ma <<= sh;
    ea -= sh;
    sh = clz64(mb) - 11;
    mb <<= sh;
    eb -= sh;
    q = ma / mb;                        /* 0 or 1 */
    r = ma % mb;
    for (i = 0; i < 5; i++) {           /* r < 2^53, so r << 11 fits */
        r <<= 11;
        q = (q << 11) | (r / mb);
        r %= mb;
    }
    return pack(k, neg, (int64_t)ea - eb - 55, q, r != 0);
}

/* ---- comparison and conversions ---- */

int fp_cmp(int k, uint64_t a, uint64_t b)
{
    int64_t x, y;

    a = trim(k, a);
    b = trim(k, b);
    if (is_nan(k, a) || is_nan(k, b)) return FP_UN;
    /* sign-magnitude to two's complement orders the values; -0 maps to 0 */
    x = (int64_t)(a & ~sign_bit(k));
    y = (int64_t)(b & ~sign_bit(k));
    if (is_neg(k, a)) x = -x;
    if (is_neg(k, b)) y = -y;
    if (x < y) return FP_LT;
    if (x > y) return FP_GT;
    return FP_EQ;
}

uint64_t fp_from_int(int k, uint64_t v, int is_signed)
{
    int neg = 0;

    if (is_signed && (v >> 63)) {
        neg = 1;
        v = 0 - v;                      /* INT64_MIN stays 2^63, which is right */
    }
    return pack(k, neg, 0, v, 0);
}

/* gcc's constant folding of an out-of-range conversion (found by compiling
 * static initializers such as (int)1e10, (unsigned)-1.0, (long)__builtin_nan("")
 * with gcc 16 and reading the data) saturates to the target type:
 *   NaN (either sign)            -> 0
 *   too big, +inf                -> the type's maximum (INT_MAX, UINT_MAX,
 *                                   127 for signed char, 255 for unsigned char ...)
 *   too small, -inf              -> the type's minimum (INT_MIN ..., 0 if unsigned)
 * This is fold_convert_const_int_from_real's rule.  The SSE instructions give
 * the "integer indefinite" 0x80000000... instead; C leaves it undefined.  The
 * range test is on the truncated value: (unsigned)-0.9 is 0 and in range. */
uint64_t fp_to_int(int k, uint64_t a, int size, int is_signed, int *ok)
{
    int nbits = size >= 1 && size < 8 ? size * 8 : 64, neg, e, big = 0, in;
    uint64_t umax = nbits == 64 ? ~(uint64_t)0 : ((uint64_t)1 << nbits) - 1;
    uint64_t smax = umax >> 1, mag = 0, m;

    a = trim(k, a);
    neg = is_neg(k, a);
    if (is_nan(k, a)) {
        *ok = 0;
        return 0;
    }
    if (is_inf(k, a)) big = 1;
    else if (!is_zero(k, a)) {
        unpack(k, a, &m, &e);
        if (e >= 0) {
            if (e >= 64 || clz64(m) < e) big = 1;
            else mag = m << e;
        } else if (e > -64) mag = m >> -e;
    }
    if (is_signed) in = !big && mag <= (neg ? smax + 1 : smax);
    else in = !big && (neg ? mag == 0 : mag <= umax);
    *ok = in;
    if (!in) {
        if (!neg) return is_signed ? smax : umax;
        return is_signed ? 0 - (smax + 1) : 0;
    }
    return neg ? 0 - mag : mag;         /* sign-extended; unsigned: mag is 0 */
}

uint64_t fp_convert(int to, int from, uint64_t a)
{
    uint64_t s, f, m;
    int e;

    if (to == from) return a;
    a = trim(from, a);
    s = is_neg(from, a) ? sign_bit(to) : 0;
    if (is_nan(from, a)) {
        /* made quiet (cvtss2sd / cvtsd2ss), payload kept from the top */
        f = (a | quiet_bit(from)) & frac_mask(from);
        f = to == FP_F64 ? f << 29 : f >> 29;
        return s | exp_mask(to) | f;
    }
    if (is_inf(from, a)) return s | exp_mask(to);
    if (is_zero(from, a)) return s;
    unpack(from, a, &m, &e);
    return pack(to, s != 0, e, m, 0);
}

/* gcc's own folding of NaN results differs from SSE in two ways (gcc 16,
 * checked on static initializers):
 *  - an invalid operation gives the canonical NaN 0x7ff8000000000000 /
 *    0x7fc00000 with the sign clear for + and - (inf - inf) and the sign
 *    sign(a) ^ sign(b) for * and / (0 * inf, 0 / 0, inf / inf): so 0.0/0.0 is
 *    +NaN, -0.0/0.0 is -NaN, while SSE always gives the negative default NaN;
 *  - __builtin_nans("") (bits 0x7ff4000000000000 / 0x7fa00000; inside gcc
 *    its payload is zero) becomes 0x7ff8000000000000 / 0x7fc00000 when made
 *    quiet, where SSE sets the quiet bit and gives 0x7ffc... / 0x7fe00000.
 *    The same bits written as __builtin_nans("0x4000000000000") fold like
 *    SSE; bits alone cannot tell the two apart, and this follows the
 *    common spelling.
 * A NaN operand otherwise propagates as in SSE (first NaN, made quiet, sign
 * kept, payload kept). */
static int gcc_nans_filler(int k, uint64_t a)
{
    return (a & ~sign_bit(k)) == (exp_mask(k) | (quiet_bit(k) >> 1));
}

uint64_t fp_gcc_fold_nan(int k, int op, uint64_t a, uint64_t b, uint64_t r)
{
    int from = k == FP_F32 ? FP_F64 : FP_F32;
    uint64_t p;

    r = trim(k, r);
    if (!is_nan(k, r)) return r;
    if (op == 'c') {
        a = trim(from, a);
        if (gcc_nans_filler(from, a))
            return (is_neg(from, a) ? sign_bit(k) : 0) | exp_mask(k) | quiet_bit(k);
        return r;
    }
    a = trim(k, a);
    b = trim(k, b);
    if (is_nan(k, a) || is_nan(k, b)) {
        p = is_nan(k, a) ? a : b;
        if (gcc_nans_filler(k, p)) return (p & sign_bit(k)) | exp_mask(k) | quiet_bit(k);
        return r;
    }
    if ((op == '*' || op == '/') && is_neg(k, a) != is_neg(k, b)) return default_nan(k);
    return exp_mask(k) | quiet_bit(k);
}

/* ---- big integers for fp_parse: little-endian 32-bit limbs ---- */

static const uint32_t pow5[14] = {
    1u, 5u, 25u, 125u, 625u, 3125u, 15625u, 78125u, 390625u, 1953125u,
    9765625u, 48828125u, 244140625u, 1220703125u
};

/* a[0..*n) = a * mul + add */
static void big_muladd(uint32_t *a, int *n, uint32_t mul, uint32_t add)
{
    uint64_t c = add;
    int i;

    for (i = 0; i < *n; i++) {
        c += (uint64_t)a[i] * mul;
        a[i] = (uint32_t)c;
        c >>= 32;
    }
    if (c) a[(*n)++] = (uint32_t)c;
}

/* a[0..n) shifted left by s bits; returns the new length (room is the caller's) */
static int big_shl(uint32_t *a, int n, int s)
{
    int w = s / 32, b = s % 32, i;

    if (n == 0) return 0;
    if (b) {
        a[n] = 0;
        for (i = n; i > 0; i--) a[i] = (a[i] << b) | (a[i - 1] >> (32 - b));
        a[0] <<= b;
        n++;
    }
    if (w) {
        for (i = n - 1; i >= 0; i--) a[i + w] = a[i];
        for (i = 0; i < w; i++) a[i] = 0;
        n += w;
    }
    while (n > 0 && a[n - 1] == 0) n--;
    return n;
}

static int big_bitlen(const uint32_t *a, int n)
{
    return n == 0 ? 0 : (n - 1) * 32 + 64 - clz64(a[n - 1]);
}

/* q = u / v (Knuth vol. 2, 4.3.1, algorithm D, as in Hacker's Delight's
 * divmnu); returns 1 when the remainder is nonzero.  u has m limbs and room
 * for m + 1, v has n >= 2 limbs with v[n - 1] != 0, m >= n; q gets m - n + 1
 * limbs.  u and v are overwritten. */
static int big_div(uint32_t *u, int m, uint32_t *v, int n, uint32_t *q)
{
    int s = clz64(v[n - 1]) - 32, i, j;
    uint64_t qhat, rhat, p, t, c, br, num;

    if (s) {                            /* normalize: v's top bit set */
        for (i = n - 1; i > 0; i--) v[i] = (v[i] << s) | (v[i - 1] >> (32 - s));
        v[0] <<= s;
        u[m] = u[m - 1] >> (32 - s);
        for (i = m - 1; i > 0; i--) u[i] = (u[i] << s) | (u[i - 1] >> (32 - s));
        u[0] <<= s;
    } else u[m] = 0;
    for (j = m - n; j >= 0; j--) {
        /* estimate from the top two limbs, then correct it (at most twice) */
        num = ((uint64_t)u[j + n] << 32) | u[j + n - 1];
        qhat = num / v[n - 1];
        rhat = num - qhat * v[n - 1];
        while (qhat > 0xffffffffu || qhat * v[n - 2] > ((rhat << 32) | u[j + n - 2])) {
            qhat--;
            rhat += v[n - 1];
            if (rhat > 0xffffffffu) break;
        }
        /* u[j..j+n] -= qhat * v */
        c = 0;
        br = 0;
        for (i = 0; i < n; i++) {
            p = qhat * v[i] + c;
            c = p >> 32;
            t = (uint64_t)u[i + j] - (p & 0xffffffffu) - br;
            u[i + j] = (uint32_t)t;
            br = (t >> 32) & 1;
        }
        t = (uint64_t)u[j + n] - c - br;
        u[j + n] = (uint32_t)t;
        if (t >> 63) {                  /* qhat was one too big: add v back */
            qhat--;
            c = 0;
            for (i = 0; i < n; i++) {
                t = (uint64_t)u[i + j] + v[i] + c;
                u[i + j] = (uint32_t)t;
                c = t >> 32;
            }
            u[j + n] += (uint32_t)c;
        }
        q[j] = (uint32_t)qhat;
    }
    for (i = 0; i < n; i++)
        if (u[i]) return 1;
    return 0;
}

/* dig[0..nd) (decimal digits, dig[0] != 0) * 10^e10, plus a tiny bit more
 * when sticky, rounded into format k.  The caller has bounded the sizes:
 * nd <= MAXDIG, nd + e10 <= 312 and e10 >= -(330 + MAXDIG). */
static uint64_t dec_to_bin(int k, const unsigned char *dig, int nd, int e10, int sticky)
{
    uint32_t u[BIGW + 2], v[BIGW + 2], q[4], c, mul;
    int un = 0, vn = 1, i, j, s, n5;
    uint64_t top;

    for (i = 0; i < nd;) {              /* M, nine digits at a time */
        c = 0;
        mul = 1;
        for (j = 0; j < 9 && i < nd; j++, i++) {
            c = c * 10 + dig[i];
            mul *= 10;
        }
        big_muladd(u, &un, mul, c);
    }
    if (e10 >= 0) {
        /* M * 5^e10 < 10^312: exact; then its top 64 bits */
        for (j = e10; j > 0; j -= 13) big_muladd(u, &un, pow5[j > 13 ? 13 : j], 0);
        if (un <= 2) {
            top = un == 2 ? (uint64_t)u[1] << 32 | u[0] : u[0];
            return pack(k, 0, e10, top, sticky);
        }
        s = (32 - big_bitlen(u, un) % 32) % 32;     /* top bit to bit 31 */
        un = big_shl(u, un, s);
        top = (uint64_t)u[un - 1] << 32 | u[un - 2];
        for (i = 0; i < un - 2; i++)
            if (u[i]) sticky = 1;
        return pack(k, 0, (int64_t)e10 - s + 32 * (un - 2), top, sticky);
    }
    /* M / 5^n5 * 2^-n5: scale so that u has 62 more bits than v, which puts
     * the quotient in [2^61, 2^63) */
    n5 = -e10;
    v[0] = 1;
    for (j = n5; j > 0; j -= 13) big_muladd(v, &vn, pow5[j > 13 ? 13 : j], 0);
    s = big_bitlen(v, vn) - big_bitlen(u, un) + 62;
    if (s >= 0) un = big_shl(u, un, s);
    else vn = big_shl(v, vn, -s);
    if (vn == 1) {                      /* algorithm D wants two limbs */
        un = big_shl(u, un, 32);
        vn = big_shl(v, vn, 32);
    }
    q[0] = q[1] = q[2] = q[3] = 0;
    if (big_div(u, un, v, vn, q)) sticky = 1;
    top = (uint64_t)q[1] << 32 | q[0];
    return pack(k, 0, (int64_t)-s - n5, top, sticky);
}

/* ---- fp_parse ---- */

static int hexval(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* an exponent [+-]digits at s[*i..n) into *v, clamped far beyond any range
 * that matters; -1 when there are no digits */
static int parse_exp(const char *s, uint32_t n, uint32_t *i, int64_t *v)
{
    int neg = 0, any = 0;
    int64_t x = 0;

    if (*i < n && (s[*i] == '+' || s[*i] == '-')) {
        neg = s[*i] == '-';
        (*i)++;
    }
    while (*i < n && s[*i] >= '0' && s[*i] <= '9') {
        if (x < ((int64_t)1 << 40)) x = x * 10 + (s[*i] - '0');
        any = 1;
        (*i)++;
    }
    if (!any) return -1;
    *v = neg ? -x : x;
    return 0;
}

/* Also accepts a plain digit string ("123", as strtod does); a leading sign
 * is not part of a C constant and is rejected, as are "inf" and "nan". */
int fp_parse(const char *s, uint32_t n, int k, uint64_t *bits)
{
    unsigned char dig[MAXDIG];
    uint32_t i = 0;
    int nd = 0, any = 0, sticky = 0, h;
    int64_t e = 0, x;
    uint64_t m = 0;

    if (k != FP_F32 && k != FP_F64) return -1;
    if (n >= 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        /* hexadecimal: keep the first 61-64 bits, the rest is sticky */
        i = 2;
        while (i < n && (h = hexval(s[i])) >= 0) {
            any = 1;
            if (m >> 60) {
                if (h) sticky = 1;
                e += 4;
            } else m = m * 16 + (uint64_t)h;
            i++;
        }
        if (i < n && s[i] == '.') {
            i++;
            while (i < n && (h = hexval(s[i])) >= 0) {
                any = 1;
                if (m >> 60) {
                    if (h) sticky = 1;
                } else {
                    m = m * 16 + (uint64_t)h;
                    e -= 4;
                }
                i++;
            }
        }
        if (!any || i >= n || (s[i] != 'p' && s[i] != 'P')) return -1;
        i++;
        if (parse_exp(s, n, &i, &x) || i != n) return -1;
        *bits = pack(k, 0, e + x, m, sticky);
        return 0;
    }

    /* decimal: significant digits into dig[], value = dig * 10^e */
    while (i < n && s[i] >= '0' && s[i] <= '9') {
        any = 1;
        if (nd > 0 || s[i] != '0') {
            if (nd < MAXDIG) dig[nd++] = (unsigned char)(s[i] - '0');
            else {
                if (s[i] != '0') sticky = 1;
                e++;
            }
        }
        i++;
    }
    if (i < n && s[i] == '.') {
        i++;
        while (i < n && s[i] >= '0' && s[i] <= '9') {
            any = 1;
            if (nd > 0 || s[i] != '0') {
                if (nd < MAXDIG) {
                    dig[nd++] = (unsigned char)(s[i] - '0');
                    e--;
                } else if (s[i] != '0') sticky = 1;
            } else e--;
            i++;
        }
    }
    if (!any) return -1;
    if (i < n && (s[i] == 'e' || s[i] == 'E')) {
        i++;
        if (parse_exp(s, n, &i, &x)) return -1;
        e += x;
    }
    if (i != n) return -1;
    while (nd > 0 && dig[nd - 1] == 0) {
        nd--;
        e++;
    }
    if (nd == 0) *bits = 0;
    else if (nd + e > 312) *bits = exp_mask(k);     /* >= 10^312: overflow */
    else if (nd + e < -330) *bits = 0;              /* < 10^-331: rounds to 0 */
    else *bits = dec_to_bin(k, dig, nd, (int)e, sticky);
    return 0;
}
