/* ports/bash/stdckdint.h -- DeviOS: C23's ckd_add, ckd_sub and ckd_mul for the OS's
 * cc, which has neither _Generic nor __builtin_*_overflow (bash's include/stdckdint.in.h needs one
 * of them).  The self-build puts this file at the root of bash's tree in its place.
 *
 * ckd_OP(r, a, b) stores a OP b, wrapped to *r's type, in *r and returns 1 when the exact result
 * does not fit in that type.  The exact result is computed as a sign and a magnitude in uintmax_t.
 * *r's signedness comes from (1 ? -1 : *(r)) < 0, which does not evaluate *r: the usual arithmetic
 * conversions make -1 unsigned exactly when *r's type is unsigned and at least as wide as int.
 * Types narrower than int count as signed, and a and b are evaluated more than once; bash's uses
 * (int, intmax_t, size_t variables) meet both limits. */
#ifndef DV_STDCKDINT_H
#define DV_STDCKDINT_H

#include <stddef.h>
#include <stdint.h>

#define __dv_sgn(e) ((1 ? -1 : (e)) < 0)
#define __dv_neg(e) (__dv_sgn(e) && (intmax_t)(e) < 0)
#define __dv_mag(e) (__dv_neg(e) ? -(uintmax_t)(intmax_t)(e) : (uintmax_t)(e))

static inline int __dv_ckd(void *r, size_t size, int rsigned, int op, int an, uintmax_t a, int bn,
                           uintmax_t b)
{
    int neg = 0, big = 0, fits;
    uintmax_t m = 0, w, top;
    if (op == 1 && b) bn = !bn;                         /* a - b = a + (-b) */
    if (op == 2) {
        m = a * b;
        big = a && m / a != b;
        neg = an != bn;
    } else if (an == bn) {
        m = a + b;
        big = m < a;
        neg = an;
    } else if (a >= b) {
        m = a - b;
        neg = an;
    } else {
        m = b - a;
        neg = bn;
    }
    if (!m) neg = 0;
    top = size >= sizeof(uintmax_t) ? UINTMAX_MAX : ((uintmax_t)1 << (8 * size)) - 1;
    if (rsigned) fits = !big && (neg ? m <= top / 2 + 1 : m <= top / 2);
    else fits = !big && !neg && m <= top;
    w = neg ? -m : m;
    if (size == 1) *(uint8_t *)r = (uint8_t)w;
    else if (size == 2) *(uint16_t *)r = (uint16_t)w;
    else if (size == 4) *(uint32_t *)r = (uint32_t)w;
    else *(uint64_t *)r = (uint64_t)w;
    return !fits;
}

#define __dv_ckd_op(op, r, a, b) \
    __dv_ckd((r), sizeof *(r), __dv_sgn(*(r)), (op), __dv_neg(a), __dv_mag(a), __dv_neg(b), __dv_mag(b))
#define ckd_add(r, a, b) __dv_ckd_op(0, r, a, b)
#define ckd_sub(r, a, b) __dv_ckd_op(1, r, a, b)
#define ckd_mul(r, a, b) __dv_ckd_op(2, r, a, b)

#endif
