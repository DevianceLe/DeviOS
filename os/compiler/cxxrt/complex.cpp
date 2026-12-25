/* complex.cpp -- functions of complex numbers, from the C library's functions of real ones.
 * The formulas for the inverse functions are W. Kahan's: they are right on both sides of the cuts. */
#include <complex>
#include <istream>
#include <sstream>
#include <math.h>

namespace std {

using C = complex<double>;

/* a product or quotient with infinite values: the direction counts */
static double box(double x, bool inf) { return ::copysign(inf ? 1.0 : 0.0, x); }
C __c_mul(double a, double b, double c, double d)
{
    bool again = false;
    if (isinf(a) || isinf(b)) { a = box(a, isinf(a)); b = box(b, isinf(b)); if (isnan(c)) c = ::copysign(0.0, c); if (isnan(d)) d = ::copysign(0.0, d); again = true; }
    if (isinf(c) || isinf(d)) { c = box(c, isinf(c)); d = box(d, isinf(d)); if (isnan(a)) a = ::copysign(0.0, a); if (isnan(b)) b = ::copysign(0.0, b); again = true; }
    if (!again && (isinf(a * c) || isinf(b * d) || isinf(a * d) || isinf(b * c))) { if (isnan(a)) a = ::copysign(0.0, a); if (isnan(b)) b = ::copysign(0.0, b); if (isnan(c)) c = ::copysign(0.0, c); if (isnan(d)) d = ::copysign(0.0, d); again = true; }
    if (!again) return C(a * c - b * d, a * d + b * c);
    return C(HUGE_VAL * (a * c - b * d), HUGE_VAL * (a * d + b * c));
}
C __c_div(double a, double b, double c, double d)
{
    const double big = fmax(fabs(c), fabs(d));
    int k = 0;
    double x = c, y = d;
    if (isfinite(big) && big != 0) { k = -ilogb(big); x = scalbn(c, k); y = scalbn(d, k); }      /* so that the squares fit */
    double re, im;
    if (fabs(x) >= fabs(y)) { const double r = y / x, n = x + y * r; re = (a + b * r) / n; im = (b - a * r) / n; }
    else { const double r = x / y, n = x * r + y; re = (a * r + b) / n; im = (b * r - a) / n; }
    re = scalbn(re, k);
    im = scalbn(im, k);
    if (isnan(re) && isnan(im)) {
        if (big == 0 && (!isnan(a) || !isnan(b))) { re = ::copysign(HUGE_VAL, c) * a; im = ::copysign(HUGE_VAL, c) * b; }
        else if ((isinf(a) || isinf(b)) && isfinite(c) && isfinite(d)) { a = box(a, isinf(a)); b = box(b, isinf(b)); re = HUGE_VAL * (a * c + b * d); im = HUGE_VAL * (b * c - a * d); }
        else if (isinf(big) && isfinite(a) && isfinite(b)) { c = box(c, isinf(c)); d = box(d, isinf(d)); re = 0.0 * (a * c + b * d); im = 0.0 * (b * c - a * d); }
    }
    return C(re, im);
}

static C times_i(const C &z) { return C(-z.imag(), z.real()); }
static C times_minus_i(const C &z) { return C(z.imag(), -z.real()); }

C __c_exp(const C &z)
{
    const double x = z.real(), y = z.imag();
    if (y == 0) return C(::exp(x), y);
    if (x == 0) return C(::cos(y), ::sin(y));
    if (isinf(x) && !isfinite(y)) return x < 0 ? C(0, 0) : C(x, NAN);
    if (x > 709) { const double e = ::exp(x - 700), f = ::exp(700.0); return C(e * ::cos(y) * f, e * ::sin(y) * f); }
    const double e = ::exp(x);
    return C(e * ::cos(y), e * ::sin(y));
}
C __c_log(const C &z)
{
    const double x = fabs(z.real()), y = fabs(z.imag()), a = ::atan2(z.imag(), z.real()), g = fmax(x, y), k = fmin(x, y);
    double h;
    if (g > 0.5 && g < 2) h = 0.5 * log1p((g - 1) * (g + 1) + k * k);       /* close to 1 the logarithm is small */
    else h = ::log(::hypot(x, y));
    return C(h, a);
}
C __c_sqrt(const C &z)
{
    double x = z.real(), y = z.imag();
    if (isinf(y)) return C(HUGE_VAL, y);
    if (x == 0 && y == 0) return C(0, y);
    if (isinf(x)) return x > 0 ? C(x, isnan(y) ? y : ::copysign(0.0, y)) : C(isnan(y) ? y : 0.0, ::copysign(HUGE_VAL, y));
    int k = 0;
    if (fabs(x) > 1e300 || fabs(y) > 1e300) { x = ldexp(x, -2); y = ldexp(y, -2); k = 1; }
    else if (fabs(x) < 1e-290 && fabs(y) < 1e-290) { x = ldexp(x, 108); y = ldexp(y, 108); k = -54; }
    const double t = ::sqrt((fabs(x) + ::hypot(x, y)) / 2), u = fabs(y) / (2 * t);
    return x >= 0 ? C(ldexp(t, k), ldexp(::copysign(u, y), k)) : C(ldexp(u, k), ldexp(::copysign(t, y), k));
}
C __c_sinh(const C &z)
{
    const double x = z.real(), y = z.imag();
    if (y == 0) return C(::sinh(x), y);
    if (x == 0) return C(x, ::sin(y));
    return C(::sinh(x) * ::cos(y), ::cosh(x) * ::sin(y));
}
C __c_cosh(const C &z)
{
    const double x = z.real(), y = z.imag();
    if (y == 0) return C(::cosh(x), x * y);
    if (x == 0) return C(::cos(y), x * y);
    return C(::cosh(x) * ::cos(y), ::sinh(x) * ::sin(y));
}
C __c_tanh(const C &z)
{
    const double x = z.real(), y = z.imag();
    if (fabs(x) > 22) return C(::copysign(1.0, x), isfinite(y) ? 4 * ::sin(y) * ::cos(y) * ::exp(-2 * fabs(x)) : ::copysign(0.0, y));
    const double t = ::tan(y), s = ::sinh(x), b = 1 + t * t, r = ::sqrt(1 + s * s);
    if (isinf(t)) return C(r / s, 1 / t);
    const double d = 1 + b * s * s;
    return C(b * r * s / d, t / d);
}
C __c_sin(const C &z) { return times_minus_i(__c_sinh(times_i(z))); }
C __c_cos(const C &z) { return __c_cosh(times_i(z)); }
C __c_tan(const C &z) { return times_minus_i(__c_tanh(times_i(z))); }

/* for very large values: log(2z) */
static bool large(const C &z) { return fabs(z.real()) > 1e150 || fabs(z.imag()) > 1e150; }
C __c_asin(const C &z)
{
    if (large(z)) { const C w = __c_log(C(fabs(z.real()), fabs(z.imag()))); return C(::copysign(1.57079632679489661923 - w.imag(), z.real()), ::copysign(w.real() + 0.69314718055994530942, z.imag())); }
    const C a = __c_sqrt(C(1 - z.real(), -z.imag())), b = __c_sqrt(C(1 + z.real(), z.imag()));
    return C(::atan2(z.real(), a.real() * b.real() - a.imag() * b.imag()), ::asinh(a.real() * b.imag() - a.imag() * b.real()));
}
C __c_acos(const C &z)
{
    if (large(z)) { const C w = __c_log(z); return C(fabs(w.imag()), ::copysign(w.real() + 0.69314718055994530942, -z.imag())); }
    const C a = __c_sqrt(C(1 - z.real(), -z.imag())), b = __c_sqrt(C(1 + z.real(), z.imag()));
    return C(2 * ::atan2(a.real(), b.real()), ::asinh(b.real() * a.imag() - b.imag() * a.real()));
}
C __c_acosh(const C &z)
{
    if (large(z)) { const C w = __c_log(z); return C(w.real() + 0.69314718055994530942, w.imag()); }
    const C a = __c_sqrt(C(z.real() - 1, z.imag())), b = __c_sqrt(C(z.real() + 1, z.imag()));
    return C(::asinh(a.real() * b.real() + a.imag() * b.imag()), 2 * ::atan2(a.imag(), b.real()));
}
C __c_atanh(const C &z)
{
    const double x = z.real(), y = z.imag();
    if (large(z)) return C(::copysign(0.0, x), ::copysign(1.57079632679489661923, y));
    const double re = 0.25 * log1p(4 * fabs(x) / ((1 - fabs(x)) * (1 - fabs(x)) + y * y));
    return C(::copysign(re, x), 0.5 * ::atan2(2 * y, (1 - x) * (1 + x) - y * y));
}
C __c_asinh(const C &z) { return times_minus_i(__c_asin(times_i(z))); }
C __c_atan(const C &z) { return times_minus_i(__c_atanh(times_i(z))); }

/* ------------------------------------------------------------------ in streams */
template<class Ch, class Tr> void __c_put(basic_ostream<Ch, Tr> &o, long double re, long double im)
{
    basic_ostringstream<Ch, Tr> s;
    s.flags(o.flags());
    s.imbue(o.getloc());
    s.precision(o.precision());
    s << static_cast<Ch>('(') << re << static_cast<Ch>(',') << im << static_cast<Ch>(')');
    o << s.str();
}
template<class Ch, class Tr> bool __c_get(basic_istream<Ch, Tr> &i, long double *v)
{
    Ch c;
    v[1] = 0;
    if (!(i >> c)) return false;
    if (c != static_cast<Ch>('(')) { i.putback(c); i >> v[0]; return !i.fail(); }
    if (!(i >> v[0] >> c)) return false;
    if (c == static_cast<Ch>(',')) { if (!(i >> v[1] >> c)) return false; }
    if (c == static_cast<Ch>(')')) return true;
    i.setstate(ios_base::failbit);
    return false;
}
template void __c_put(ostream &, long double, long double);
template void __c_put(wostream &, long double, long double);
template bool __c_get(istream &, long double *);
template bool __c_get(wistream &, long double *);

}
