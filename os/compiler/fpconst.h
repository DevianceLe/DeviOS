/* fpconst.h -- integer-only IEEE 754 binary32 / binary64 arithmetic for the
 * x86-64 compiler: floating constants and constant
 * folding without the host's floating point (the bootstrap rule: the
 * compiler's own sources use no float).  Linked only into the x86-64
 * compilers (hostcc, cc64.bin), never into the i386 cc.bin.
 *
 * A value is its bit pattern in a uint64_t: a double's 64 bits, or a float's
 * 32 bits in the low half (the high half zero).  K names the format:
 * FP_F32 (float) or FP_F64 (double; also long double under -mlong-double-64).
 * Every operation rounds to nearest, ties to even, with subnormals, overflow
 * to infinity and NaNs as the x86-64 SSE instructions give them (addsd,
 * mulsd, divsd, cvtsi2sd, cvtsd2ss ...), except where a function says it
 * follows gcc's constant folding instead. */
#ifndef FPCONST_H
#define FPCONST_H

#include "stdint.h"

enum { FP_F32 = 4, FP_F64 = 8 };

/* a C floating constant s[0..n) without its suffix (f F l L are the caller's):
 * decimal ("1.5", "1.", ".5", "1e10", "1E-5", "2.5e+3", digits of any length)
 * or hexadecimal ("0x1.8p3", "0X.8P-1", "0x1p+4"; the binary exponent is
 * required), to format k, correctly rounded.  Returns 0 and *bits, or -1 when
 * s is not a floating constant.  Overflow gives infinity, underflow a
 * subnormal or zero (as strtod / gcc do).  A plain digit string ("12") is
 * accepted too; a sign, "inf", "nan" and anything after the number are not. */
int      fp_parse(const char *s, uint32_t n, int k, uint64_t *bits);

uint64_t fp_add(int k, uint64_t a, uint64_t b);
uint64_t fp_sub(int k, uint64_t a, uint64_t b);
uint64_t fp_mul(int k, uint64_t a, uint64_t b);
uint64_t fp_div(int k, uint64_t a, uint64_t b);
uint64_t fp_neg(int k, uint64_t a);            /* flips the sign bit only */

/* a compared with b: FP_LT, FP_EQ, FP_GT, or FP_UN (a or b is a NaN);
 * -0 == +0 */
enum { FP_LT = 0, FP_EQ = 1, FP_GT = 2, FP_UN = 3 };
int      fp_cmp(int k, uint64_t a, uint64_t b);

int      fp_isnan(int k, uint64_t a);
int      fp_isinf(int k, uint64_t a);
int      fp_iszero(int k, uint64_t a);         /* +0 or -0 (a NaN is not zero) */

/* the integer v (signed when is_signed, else unsigned; 64-bit) as format k,
 * correctly rounded */
uint64_t fp_from_int(int k, uint64_t v, int is_signed);

/* a (format k) truncated toward zero to an integer of `size` bytes (1, 2, 4,
 * 8), signed or not, returned sign- or zero-extended to 64 bits.  *ok = 1
 * when a is in the range of that type (after truncation), else 0 (NaN,
 * infinity, too big: undefined in C) and the result is what gcc's constant
 * folding gives for it: NaN -> 0, otherwise saturated to the type's minimum or
 * maximum ((int)1e10 = INT_MAX, (unsigned)-1.0 = 0, (signed char)1e3 = 127).
 * Not for _Bool, which compares with zero instead of truncating. */
uint64_t fp_to_int(int k, uint64_t a, int size, int is_signed, int *ok);

/* a in format `from` converted to format `to` (float <-> double; the same
 * format returns a unchanged) */
uint64_t fp_convert(int to, int from, uint64_t a);

/* the quiet NaN gcc's __builtin_nan("") / __builtin_nanf("") gives, and
 * gcc's __builtin_inf(), in format k */
uint64_t fp_nan(int k);
uint64_t fp_inf(int k);

/* optional gcc compatibility: r, the result of fp_add / fp_sub / fp_mul /
 * fp_div (op '+' '-' '*' '/') on a and b in format k, or of fp_convert
 * (op 'c': a is the source in the other format, b unused), mapped to the
 * NaN gcc's own constant folding gives; anything else is returned unchanged.
 * gcc gives the invalid operations (inf - inf, 0 * inf, 0 / 0, inf / inf)
 * the NaN 0x7ff8000000000000 / 0x7fc00000 with the sign clear for + and -
 * and sign(a) ^ sign(b) for * and /, where SSE gives the sign set; and gcc
 * quiets __builtin_nans("") (0x7ff4000000000000 / 0x7fa00000) to
 * 0x7ff8000000000000 / 0x7fc00000, where SSE gives 0x7ffc... / 0x7fe00000.
 * The operands are needed: the sign depends on them, and a NaN operand
 * (say -__builtin_nan("") + 1.0) propagates unchanged in both. */
uint64_t fp_gcc_fold_nan(int k, int op, uint64_t a, uint64_t b, uint64_t r);

#endif
