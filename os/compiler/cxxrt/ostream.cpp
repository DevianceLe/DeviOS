/* ostream.cpp -- writing texts and numbers to a stream */
#include <locale>
#include <ostream>
#include <limits.h>
#include <stdio.h>
#include <string.h>

namespace std {

template<class C, class T> basic_ostream<C, T>::~basic_ostream() {}
template<class C, class T> basic_ostream<C, T>::sentry::sentry(basic_ostream &o) : _M_o(o), _M_ok(false)
{
    if (o.tie() && o.good()) o.tie()->flush();
    if (o.good()) _M_ok = true;
    else if (o.bad()) o.setstate(ios_base::failbit);
}
template<class C, class T> basic_ostream<C, T>::sentry::~sentry()
{
    if ((_M_o.flags() & ios_base::unitbuf) && _M_o.good() && !uncaught_exceptions() && _M_o.rdbuf() && _M_o.rdbuf()->pubsync() == -1) _M_o.__set_quiet(ios_base::badbit);
}

/* what comes out of the buffer's functions as an exception sets badbit; it goes on only if the program asked for that */
#define GUARDED(...) try { __VA_ARGS__ } catch (...) { this->__set_quiet(ios_base::badbit); if (this->exceptions() & ios_base::badbit) throw; }

template<class C, class T> static bool fill_up(basic_streambuf<C, T> *b, C fill, streamsize n)
{
    C part[32];
    for (C &c : part) c = fill;
    while (n > 0) {
        const streamsize m = n < 32 ? n : 32;
        if (b->sputn(part, m) != m) return false;
        n -= m;
    }
    return true;
}
/* n characters with the stream's width; with "internal" the filling goes in after the first `split` */
template<class C, class T> static bool put_wide(basic_ostream<C, T> &o, const C *s, streamsize n, streamsize split)
{
    basic_streambuf<C, T> *b = o.rdbuf();
    const streamsize pad = o.width() - n;
    o.width(0);
    if (pad <= 0) return b->sputn(s, n) == n;
    const ios_base::fmtflags a = o.flags() & ios_base::adjustfield;
    const streamsize first = a == ios_base::left ? n : a == ios_base::internal ? split : 0;
    return b->sputn(s, first) == first && fill_up(b, o.fill(), pad) && b->sputn(s + first, n - first) == n - first;
}
template<class C, class T> basic_ostream<C, T> &basic_ostream<C, T>::__text(const C *s, streamsize n)
{
    sentry ok(*this);
    if (ok) {
        bool good = true;
        GUARDED(good = put_wide(*this, s, n, 0);)
        if (!good) this->setstate(ios_base::badbit);
    }
    return *this;
}
template<class C, class T> basic_ostream<C, T> &basic_ostream<C, T>::__text8(const char *s, streamsize n)
{
    if constexpr (sizeof(C) == 1) return __text(s, n);
    else {
        basic_string<C> w;
        for (streamsize i = 0; i < n; i++) w.push_back(this->widen(s[i]));
        return __text(w.data(), n);
    }
}

/* a number: s has a sign and a 0x (`lead` characters), then `whole` digits before the point, then the rest.
 * "internal" fills after the sign, or after the 0x if there is no sign. */
template<class C, class T> static void put_number(basic_ostream<C, T> &o, const char *s, int n, int lead, int whole, const char *unit = nullptr)
{
    typename basic_ostream<C, T>::sentry ok(o);
    if (!ok) return;
    const int split = n && (s[0] == '-' || s[0] == '+') ? 1 : lead;
    bool good = true;
    try {
        if constexpr (sizeof(C) == 1) if (!unit && o.__loc().__plain()) { good = put_wide(o, s, n, split); n = 0; }
        if (n) {
            basic_string<C> w;
            string groups;
            C point = C('.'), sep = C();
            if (!o.__loc().__plain()) {
                const numpunct<C> &np = use_facet<numpunct<C>>(o.__loc());
                groups = np.grouping();
                point = np.decimal_point();
                sep = np.thousands_sep();
            }
            if (whole > 1 && !groups.empty()) {
                /* from the right: how many digits stand in each group */
                size_t g = 0;
                int left = whole;
                string sizes;
                for (;;) {
                    const char k = groups[g];
                    if (k <= 0 || k == CHAR_MAX || k >= left) break;
                    sizes.push_back(k);
                    left -= k;
                    if (g + 1 < groups.size()) g++;
                }
                for (int i = 0; i < lead + left; i++) w.push_back(o.widen(s[i]));
                int at = lead + left;
                for (size_t i = sizes.size(); i-- > 0; ) { w.push_back(sep); for (int k = 0; k < sizes[i]; k++) w.push_back(o.widen(s[at++])); }
            } else for (int i = 0; i < lead + whole; i++) w.push_back(o.widen(s[i]));
            for (int i = lead + whole; i < n; i++) w.push_back(s[i] == '.' ? point : o.widen(s[i]));
            if (unit) while (*unit) w.push_back(o.widen(*unit++));
            good = put_wide(o, w.data(), static_cast<streamsize>(w.size()), unit ? 0 : split);
        }
    } catch (...) {
        o.__set_quiet(ios_base::badbit);
        if (o.exceptions() & ios_base::badbit) throw;
    }
    if (!good) o.setstate(ios_base::badbit);
}
template<class C, class T> static void put_int(basic_ostream<C, T> &o, unsigned long v, bool neg, bool with_sign, ios_base::fmtflags fl, const char *unit = nullptr)
{
    char buf[32], *e = buf + sizeof(buf), *p = e;
    const ios_base::fmtflags base = fl & ios_base::basefield;
    int lead = 0;
    if (base == ios_base::hex) {
        const char *d = fl & ios_base::uppercase ? "0123456789ABCDEF" : "0123456789abcdef";
        const bool zero = v == 0;
        do *--p = d[v & 15]; while (v >>= 4);
        if ((fl & ios_base::showbase) && !zero) { *--p = fl & ios_base::uppercase ? 'X' : 'x'; *--p = '0'; lead = 2; }
    } else if (base == ios_base::oct) {
        const bool zero = v == 0;
        do *--p = static_cast<char>('0' + (v & 7)); while (v >>= 3);
        if ((fl & ios_base::showbase) && !zero) *--p = '0';
    } else {
        do *--p = static_cast<char>('0' + v % 10); while (v /= 10);
        if (neg) { *--p = '-'; lead = 1; }
        else if (with_sign && (fl & ios_base::showpos)) { *--p = '+'; lead = 1; }
    }
    put_number(o, p, static_cast<int>(e - p), lead, static_cast<int>(e - p) - lead, unit);
}
/* hex and oct show a negative number as the unsigned one of the same type */
template<class C, class T, class S> static void put_signed(basic_ostream<C, T> &o, S v, const char *unit = nullptr)
{
    const ios_base::fmtflags base = o.flags() & ios_base::basefield;
    if (base == ios_base::hex || base == ios_base::oct) put_int(o, static_cast<make_unsigned_t<S>>(v), false, false, o.flags(), unit);
    else put_int(o, v < 0 ? -static_cast<unsigned long>(v) : static_cast<unsigned long>(v), v < 0, true, o.flags(), unit);
}
template<class C, class T, class F> static void put_real(basic_ostream<C, T> &o, F v, const char *unit = nullptr)
{
    const ios_base::fmtflags fl = o.flags(), ff = fl & ios_base::floatfield;
    char fmt[16], *f = fmt;
    *f++ = '%';
    if (fl & ios_base::showpos) *f++ = '+';
    if (fl & ios_base::showpoint) *f++ = '#';
    const bool hex = ff == ios_base::floatfield;
    if (!hex) { *f++ = '.'; *f++ = '*'; }
    if constexpr (sizeof(F) > sizeof(double)) *f++ = 'L';
    *f++ = ff == ios_base::fixed ? 'f' : ff == ios_base::scientific ? 'e' : hex ? 'a' : 'g';
    if (fl & ios_base::uppercase) f[-1] = static_cast<char>(f[-1] - 32);
    *f = 0;
    const streamsize p = o.precision();
    const int prec = p < 0 ? 6 : p > INT_MAX / 2 ? INT_MAX / 2 : static_cast<int>(p);
    char small[128], *s = small, *big = nullptr;
    int n = hex ? snprintf(small, sizeof(small), fmt, v) : snprintf(small, sizeof(small), fmt, prec, v);
    if (n >= static_cast<int>(sizeof(small))) {
        s = big = new char[static_cast<size_t>(n) + 1];
        n = hex ? snprintf(s, static_cast<size_t>(n) + 1, fmt, v) : snprintf(s, static_cast<size_t>(n) + 1, fmt, prec, v);
    }
    struct Free { char *p; ~Free() { delete[] p; } } freed{big};
    if (n < 0) { o.setstate(ios_base::badbit); return; }
    int lead = s[0] == '-' || s[0] == '+' ? 1 : 0, whole = 0;
    if (hex && s[lead] == '0' && (s[lead + 1] | 32) == 'x') lead += 2;
    while (lead + whole < n && s[lead + whole] >= '0' && s[lead + whole] <= '9') whole++;
    put_number(o, s, n, lead, whole, unit);
}

template<class C, class T> basic_ostream<C, T> &basic_ostream<C, T>::operator<<(bool v)
{
    if (!(this->flags() & ios_base::boolalpha)) { put_signed(*this, static_cast<long>(v)); return *this; }
    if (sizeof(C) == 1 && this->_M_loc.__plain()) return __text8(v ? "true" : "false", v ? 4 : 5);
    const numpunct<C> &np = use_facet<numpunct<C>>(this->_M_loc);
    const basic_string<C> s = v ? np.truename() : np.falsename();
    return __text(s.data(), static_cast<streamsize>(s.size()));
}
template<class C, class T> basic_ostream<C, T> &basic_ostream<C, T>::operator<<(short v) { put_signed(*this, v); return *this; }
template<class C, class T> basic_ostream<C, T> &basic_ostream<C, T>::operator<<(unsigned short v) { put_int(*this, v, false, false, this->flags()); return *this; }
template<class C, class T> basic_ostream<C, T> &basic_ostream<C, T>::operator<<(int v) { put_signed(*this, v); return *this; }
template<class C, class T> basic_ostream<C, T> &basic_ostream<C, T>::operator<<(unsigned v) { put_int(*this, v, false, false, this->flags()); return *this; }
template<class C, class T> basic_ostream<C, T> &basic_ostream<C, T>::operator<<(long v) { put_signed(*this, v); return *this; }
template<class C, class T> basic_ostream<C, T> &basic_ostream<C, T>::operator<<(unsigned long v) { put_int(*this, v, false, false, this->flags()); return *this; }
template<class C, class T> basic_ostream<C, T> &basic_ostream<C, T>::operator<<(long long v) { put_signed(*this, v); return *this; }
template<class C, class T> basic_ostream<C, T> &basic_ostream<C, T>::operator<<(unsigned long long v) { put_int(*this, v, false, false, this->flags()); return *this; }
template<class C, class T> basic_ostream<C, T> &basic_ostream<C, T>::operator<<(float v) { put_real(*this, static_cast<double>(v)); return *this; }
template<class C, class T> basic_ostream<C, T> &basic_ostream<C, T>::operator<<(double v) { put_real(*this, v); return *this; }
template<class C, class T> basic_ostream<C, T> &basic_ostream<C, T>::operator<<(long double v)
{
    if constexpr (sizeof(long double) == sizeof(double)) put_real(*this, static_cast<double>(v)); else put_real(*this, v);
    return *this;
}
template<class C, class T> basic_ostream<C, T> &basic_ostream<C, T>::__with_unit(long v, const char *unit) { put_signed(*this, v, unit); return *this; }
template<class C, class T> basic_ostream<C, T> &basic_ostream<C, T>::__with_unit(long double v, const char *unit)
{
    if constexpr (sizeof(long double) == sizeof(double)) put_real(*this, static_cast<double>(v), unit); else put_real(*this, v, unit);
    return *this;
}
template<class C, class T> basic_ostream<C, T> &basic_ostream<C, T>::operator<<(const void *p)
{
    put_int(*this, reinterpret_cast<unsigned long>(p), false, false, (this->flags() & ~(ios_base::basefield | ios_base::uppercase)) | ios_base::hex | ios_base::showbase);
    return *this;
}
template<class C, class T> basic_ostream<C, T> &basic_ostream<C, T>::operator<<(nullptr_t) { return __text8("nullptr", 7); }
template<class C, class T> basic_ostream<C, T> &basic_ostream<C, T>::operator<<(basic_streambuf<C, T> *b)
{
    ios_base::iostate err = ios_base::goodbit;
    sentry ok(*this);
    if (ok && b) {
        try {
            bool any = false;
            for (typename T::int_type c = b->sgetc(); !T::eq_int_type(c, T::eof()); c = b->snextc()) {
                if (T::eq_int_type(this->rdbuf()->sputc(T::to_char_type(c)), T::eof())) break;
                any = true;
            }
            if (!any) err |= ios_base::failbit;
        } catch (...) { this->__set_quiet(ios_base::failbit); if (this->exceptions() & ios_base::failbit) throw; }
    } else if (!b) err |= ios_base::badbit;
    if (err) this->setstate(err);
    return *this;
}
template<class C, class T> basic_ostream<C, T> &basic_ostream<C, T>::put(C c)
{
    sentry ok(*this);
    if (ok) {
        bool good = true;
        GUARDED(good = !T::eq_int_type(this->rdbuf()->sputc(c), T::eof());)
        if (!good) this->setstate(ios_base::badbit);
    }
    return *this;
}
template<class C, class T> basic_ostream<C, T> &basic_ostream<C, T>::write(const C *s, streamsize n)
{
    sentry ok(*this);
    if (ok) {
        bool good = true;
        GUARDED(good = this->rdbuf()->sputn(s, n) == n;)
        if (!good) this->setstate(ios_base::badbit);
    }
    return *this;
}
template<class C, class T> basic_ostream<C, T> &basic_ostream<C, T>::flush()
{
    if (this->rdbuf()) {
        sentry ok(*this);
        if (ok) {
            bool good = true;
            GUARDED(good = this->rdbuf()->pubsync() != -1;)
            if (!good) this->setstate(ios_base::badbit);
        }
    }
    return *this;
}
template<class C, class T> typename T::pos_type basic_ostream<C, T>::tellp()
{
    pos_type p(off_type(-1));
    if (!this->fail()) { GUARDED(p = this->rdbuf()->pubseekoff(0, ios_base::cur, ios_base::out);) }
    return p;
}
template<class C, class T> basic_ostream<C, T> &basic_ostream<C, T>::seekp(pos_type p)
{
    if (!this->fail()) {
        bool good = true;
        GUARDED(good = this->rdbuf()->pubseekpos(p, ios_base::out) != pos_type(off_type(-1));)
        if (!good) this->setstate(ios_base::failbit);
    }
    return *this;
}
template<class C, class T> basic_ostream<C, T> &basic_ostream<C, T>::seekp(off_type o, ios_base::seekdir d)
{
    if (!this->fail()) {
        bool good = true;
        GUARDED(good = this->rdbuf()->pubseekoff(o, d, ios_base::out) != pos_type(off_type(-1));)
        if (!good) this->setstate(ios_base::failbit);
    }
    return *this;
}
template class basic_ostream<char>;
template class basic_ostream<wchar_t>;

}
