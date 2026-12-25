/* charconv.cpp -- numbers to text and back.  For floating-point numbers the C library does the exact arithmetic; here is
 * the search for the shortest digits, the layout and the strict rules of from_chars. */
#include <charconv>
#include <cmath>
#include <limits>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace std {

static const unsigned long ten[20] = {0, 10, 100, 1000, 10000, 100000, 1000000, 10000000, 100000000, 1000000000, 10000000000, 100000000000, 1000000000000, 10000000000000,
    100000000000000, 1000000000000000, 10000000000000000, 100000000000000000, 1000000000000000000, 10000000000000000000ul};
to_chars_result __put_int(char *f, char *l, unsigned long v, bool neg, int base) noexcept
{
    const unsigned long b = static_cast<unsigned long>(base);
    int n = 1;                                              /* so many digits */
    if (base == 10) while (n < 20 && v >= ten[n]) n++; else for (unsigned long w = v; w >= b; w /= b) n++;
    if (l - f < n + neg) return {l, errc::value_too_large};
    if (neg) *f++ = '-';
    char *const e = f + n, *p = e;
    if (base == 10) do *--p = static_cast<char>('0' + v % 10); while (v /= 10);
    else do { const unsigned d = static_cast<unsigned>(v % b); *--p = static_cast<char>(d < 10 ? '0' + d : 'a' + d - 10); } while (v /= b);
    return {e, errc()};
}
static int digit(char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'z' ? c - 'a' + 10 : c >= 'A' && c <= 'Z' ? c - 'A' + 10 : 99; }
const char *__get_int(const char *f, const char *l, int base, unsigned long &v, bool &over) noexcept
{
    const unsigned long b = static_cast<unsigned long>(base);
    unsigned long n = 0;
    for (; f != l; ++f) {
        const int d = digit(*f);
        if (d >= base) break;
        if (n > (~0ul - static_cast<unsigned long>(d)) / b) over = true;
        n = n * b + static_cast<unsigned long>(d);
    }
    v = n;
    return f;
}

namespace {
struct Errno { int old = errno; ~Errno() { errno = old; } };

template<class T> int print(char *b, size_t n, char kind, int prec, T v)
{
    char how[8] = "%.*";
    char *h = how + 3;
    if (sizeof(T) > sizeof(double)) *h++ = 'L';
    *h++ = kind; *h = 0;
    if constexpr (sizeof(T) > sizeof(double)) return snprintf(b, n, how, prec, v); else return snprintf(b, n, how, prec, static_cast<double>(v));
}
template<class T> T parse(const char *s)
{
    if constexpr (sizeof(T) == sizeof(float)) return strtof(s, nullptr); else if constexpr (sizeof(T) == sizeof(double)) return static_cast<T>(strtod(s, nullptr)); else return strtold(s, nullptr);
}

/* v = d[0].d[1]d[2]... * 10^e, n digits */
struct Digits { char d[40]; int n, e; };
void take(Digits &r, const char *s)
{
    r.n = 0;
    for (; *s && *s != 'e'; ++s) if (*s >= '0' && *s <= '9') r.d[r.n++] = *s;
    r.e = *s ? atoi(s + 1) : 0;
}
template<class T> bool gives(const Digits &r, T v) { char b[60]; snprintf(b, sizeof b, "%.*se%d", r.n, r.d, r.e - r.n + 1); return parse<T>(b) == v; }
/* The fewest digits that mean v (> 0) and no other number.  With digits10 digits every decimal number survives, so a
 * number that has a short form shows it there with zeros behind; denormal ones have less room and start with one digit. */
template<class T> void shortest(T v, Digits &r)
{
    /* most numbers people write are n / 10^k with a small n: both are exact here, so the division rounds once, as
     * reading the digits does; the first k that fits has the fewest digits */
    constexpr int powers = sizeof(T) == sizeof(float) ? 10 : sizeof(T) == sizeof(double) ? 22 : 27;
    constexpr T end = sizeof(T) == sizeof(float) ? T(1e6) : sizeof(T) == sizeof(double) ? T(1e15) : T(1e18);
    T ten = 1;
    for (int k = 0; k <= powers && v * ten < end; k++, ten *= 10) {
        unsigned long n = static_cast<unsigned long>(v * ten + T(0.5));
        if (n == 0 || static_cast<T>(n) / ten != v) continue;
        r.e = -k - 1;
        char *q = r.d + sizeof r.d;
        for (; n; n /= 10, r.e++) *--q = static_cast<char>('0' + n % 10);
        r.n = static_cast<int>(r.d + sizeof r.d - q);
        memmove(r.d, q, static_cast<size_t>(r.n));
        while (r.n > 1 && r.d[r.n - 1] == '0') r.n--;
        return;
    }
    int two;
    const bool power = frexp(v, &two) == T(0.5);
    for (int p = v < numeric_limits<T>::min() ? 1 : numeric_limits<T>::digits10;; p++) {
        char b[60];
        print(b, sizeof b, 'e', p - 1, v);
        take(r, b);
        if (p >= numeric_limits<T>::max_digits10 || gives(r, v)) break;
        /* below a power of two the numbers lie closer: then the next decimal number above may be the only one that fits */
        if (power) {
            int k = r.n - 1;
            while (k >= 0 && r.d[k] == '9') r.d[k--] = '0';
            if (k >= 0) r.d[k]++; else { r.d[0] = '1'; r.e++; }
            if (gives(r, v)) break;
        }
    }
    while (r.n > 1 && r.d[r.n - 1] == '0') r.n--;
}

/* text that grows: most of it fits into the object */
struct Text {
    char room[512], *p = room;
    size_t n = 0, most = sizeof room;
    ~Text() { if (p != room) free(p); }
    bool need(size_t k)
    {
        if (k <= most) return true;
        char *q = static_cast<char *>(malloc(k));
        if (!q) return false;
        memcpy(q, p, n);
        if (p != room) free(p);
        p = q; most = k;
        return true;
    }
    void put(char c) { p[n++] = c; }                        /* the callers know that there is room */
    void put(const char *s, size_t k) { memcpy(p + n, s, k); n += k; }
    void zeros(int k) { while (k-- > 0) put('0'); }
    void exponent(int e, bool two)
    {
        char b[16];
        put(b, static_cast<size_t>(snprintf(b, sizeof b, two ? "%+03d" : "%+d", e)));
    }
    to_chars_result to(char *f, char *l) const { if (static_cast<size_t>(l - f) < n) return {l, errc::value_too_large}; memcpy(f, p, n); return {f + n, errc()}; }
};
template<class T> void put_fixed(Text &t, T v, const Digits &r)
{
    if (r.e >= r.n - 1) {                                   /* a whole number, which is written exactly */
        const int k = print(t.p + t.n, t.most - t.n, 'f', 0, v);
        if (static_cast<size_t>(k) >= t.most - t.n) { if (!t.need(t.n + static_cast<size_t>(k) + 1)) return; print(t.p + t.n, t.most - t.n, 'f', 0, v); }
        t.n += static_cast<size_t>(k);
    } else if (r.e >= 0) { t.put(r.d, static_cast<size_t>(r.e + 1)); t.put('.'); t.put(r.d + r.e + 1, static_cast<size_t>(r.n - r.e - 1)); }
    else { if (!t.need(t.n + static_cast<size_t>(-r.e + r.n + 2))) return; t.put("0.", 2); t.zeros(-r.e - 1); t.put(r.d, static_cast<size_t>(r.n)); }
}
void put_scientific(Text &t, const Digits &r)
{
    t.put(r.d[0]);
    if (r.n > 1) { t.put('.'); t.put(r.d + 1, static_cast<size_t>(r.n - 1)); }
    t.put('e'); t.exponent(r.e, true);
}
/* 1.8p+0: the first digit is 1 (0 for 0, 2 when 1.fff was rounded up); prec < 0: as many digits as it needs */
template<class T> void put_hex(Text &t, T v, int prec)
{
    int e = 0;
    unsigned long m = 0;                                    /* 1 + 63 bits */
    char first = '0';
    if (v != 0) { first = '1'; m = static_cast<unsigned long>(ldexp(frexp(v, &e), 64)); e--; }
    if (prec >= 0 && prec < 15 && m) {                      /* round to the even one */
        const int cut = 63 - 4 * prec;
        const unsigned long unit = 1ul << cut, rest = m & (unit - 1), half = unit >> 1;
        m -= rest;
        if (rest > half || (rest == half && (m & unit))) { m += unit; if (m < unit) first = '2'; }
    }
    t.put(first);
    m <<= 1;
    if (prec != 0 && (m || prec > 0)) t.put('.');
    if (prec > 0 && !t.need(t.n + static_cast<size_t>(prec) + 16)) return;
    for (int k = 0; prec < 0 ? m != 0 : k < prec; k++) { t.put("0123456789abcdef"[m >> 60]); m <<= 4; }
    t.put('p'); t.exponent(e, false);
}
enum Way { PLAIN, SHORT, EXACT };
template<class T> to_chars_result convert(char *f, char *l, T v, Way way, chars_format fmt, int prec) noexcept
{
    Errno keep;
    Text t;
    if (signbit(v)) { t.put('-'); v = -v; }
    if (isnan(v)) t.put("nan", 3);
    else if (isinf(v)) t.put("inf", 3);
    else if (fmt == chars_format::hex) put_hex(t, v, way == EXACT ? (prec < 0 ? 6 : prec) : -1);
    else if (way == EXACT) {
        const char kind = fmt == chars_format::fixed ? 'f' : fmt == chars_format::scientific ? 'e' : 'g';
        if (prec < 0) prec = 6;
        const int k = print(t.p + t.n, t.most - t.n, kind, prec, v);
        if (k < 0) return {l, errc::value_too_large};
        if (static_cast<size_t>(k) >= t.most - t.n) {
            if (k > l - f || !t.need(t.n + static_cast<size_t>(k) + 1)) return {l, errc::value_too_large};
            print(t.p + t.n, t.most - t.n, kind, prec, v);
        }
        t.n += static_cast<size_t>(k);
    } else {
        Digits r = {{'0'}, 1, 0};
        if (v != 0) shortest(v, r);
        bool fixed = fmt == chars_format::fixed;
        if (way == PLAIN) {                                 /* the shorter of the two; fixed if they are equal */
            const int sci = r.n + (r.n > 1) + (r.e > -100 && r.e < 100 ? 4 : r.e > -1000 && r.e < 1000 ? 5 : 6), fix = r.e >= r.n - 1 ? r.e + 1 : r.e >= 0 ? r.n + 1 : r.n + 1 - r.e;
            fixed = fix <= sci;
        } else if (fmt == chars_format::general) fixed = r.e >= -4 && r.e < 6;
        if (fixed) put_fixed(t, v, r); else put_scientific(t, r);
    }
    return t.to(f, l);
}

bool is_digit(char c, bool hex) { return (c >= '0' && c <= '9') || (hex && ((c | 32) >= 'a' && (c | 32) <= 'f')); }
bool starts(const char *f, const char *l, const char *word) { for (; *word; ++word, ++f) if (f == l || (*f | 32) != *word) return false; return true; }
template<class T> from_chars_result read(const char *f, const char *l, T &v, chars_format fmt) noexcept
{
    const char *p = f;
    const bool neg = p != l && *p == '-', hex = fmt == chars_format::hex;
    if (neg) ++p;
    if (starts(p, l, "inf")) { v = neg ? -numeric_limits<T>::infinity() : numeric_limits<T>::infinity(); return {p + (starts(p, l, "infinity") ? 8 : 3), errc()}; }
    if (starts(p, l, "nan")) {
        p += 3;
        if (p != l && *p == '(') { const char *q = p + 1; while (q != l && (digit(*q) < 99 || *q == '_')) ++q; if (q != l && *q == ')') p = q + 1; }
        v = neg ? -numeric_limits<T>::quiet_NaN() : numeric_limits<T>::quiet_NaN();
        return {p, errc()};
    }
    const char *digits = p;
    bool any = false, some = false;                         /* there is a digit; one that is not 0 */
    for (; p != l && is_digit(*p, hex); ++p) { any = true; some = some || *p != '0'; }
    if (p != l && *p == '.') { const char *q = p + 1; for (; q != l && is_digit(*q, hex); ++q) { any = true; some = some || *q != '0'; } if (any) p = q; }
    if (!any) return {f, errc::invalid_argument};
    bool power = false;
    if (fmt != chars_format::fixed && p != l && (*p | 32) == (hex ? 'p' : 'e')) {
        const char *q = p + 1;
        if (q != l && (*q == '+' || *q == '-')) ++q;
        if (q != l && is_digit(*q, false)) { power = true; while (q != l && is_digit(*q, false)) ++q; p = q; }
    }
    if (fmt == chars_format::scientific && !power) return {f, errc::invalid_argument};
    Text t;
    if (!t.need(static_cast<size_t>(p - digits) + 4)) return {p, errc::not_enough_memory};
    if (hex) t.put("0x", 2);
    t.put(digits, static_cast<size_t>(p - digits));
    t.put('\0');
    Errno keep;
    const T r = parse<T>(t.p);
    if (isinf(r) || (r == 0 && some)) return {p, errc::result_out_of_range};
    v = neg ? -r : r;
    return {p, errc()};
}
}

/* where long double is double, there is only one of the two */
using Long = conditional_t<sizeof(long double) == sizeof(double), double, long double>;
to_chars_result to_chars(char *f, char *l, float v) noexcept { return convert(f, l, v, PLAIN, chars_format::general, 0); }
to_chars_result to_chars(char *f, char *l, double v) noexcept { return convert(f, l, v, PLAIN, chars_format::general, 0); }
to_chars_result to_chars(char *f, char *l, long double v) noexcept { return convert(f, l, static_cast<Long>(v), PLAIN, chars_format::general, 0); }
to_chars_result to_chars(char *f, char *l, float v, chars_format m) noexcept { return convert(f, l, v, SHORT, m, 0); }
to_chars_result to_chars(char *f, char *l, double v, chars_format m) noexcept { return convert(f, l, v, SHORT, m, 0); }
to_chars_result to_chars(char *f, char *l, long double v, chars_format m) noexcept { return convert(f, l, static_cast<Long>(v), SHORT, m, 0); }
to_chars_result to_chars(char *f, char *l, float v, chars_format m, int p) noexcept { return convert(f, l, static_cast<double>(v), EXACT, m, p); }
to_chars_result to_chars(char *f, char *l, double v, chars_format m, int p) noexcept { return convert(f, l, v, EXACT, m, p); }
to_chars_result to_chars(char *f, char *l, long double v, chars_format m, int p) noexcept { return convert(f, l, static_cast<Long>(v), EXACT, m, p); }
from_chars_result from_chars(const char *f, const char *l, float &v, chars_format m) noexcept { return read(f, l, v, m); }
from_chars_result from_chars(const char *f, const char *l, double &v, chars_format m) noexcept { return read(f, l, v, m); }
from_chars_result from_chars(const char *f, const char *l, long double &v, chars_format m) noexcept
{
    Long x = 0;
    const from_chars_result r = read(f, l, x, m);
    if (r.ec == errc()) v = x;
    return r;
}

}
