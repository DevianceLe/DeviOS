/* istream.cpp -- reading texts and numbers from a stream */
#include <istream>
#include <locale>
#include <limits>
#include <float.h>
#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <wctype.h>

namespace std {

template<class C, class T> basic_istream<C, T>::~basic_istream() {}
template<class C, class T> basic_iostream<C, T>::~basic_iostream() {}

static bool blank(char c, const locale &) { return c == ' ' || (c >= 9 && c <= 13); }
static bool blank(wchar_t c, const locale &) { return iswspace(static_cast<wint_t>(c)) != 0; }

template<class C, class T> basic_istream<C, T>::sentry::sentry(basic_istream &s, bool noskip) : _M_ok(false)
{
    ios_base::iostate err = ios_base::goodbit;
    if (s.good()) {
        try {
            if (s.tie()) s.tie()->flush();
            if (!noskip && (s.flags() & ios_base::skipws)) {
                basic_streambuf<C, T> *b = s.rdbuf();
                typename T::int_type c = b->sgetc();
                while (!T::eq_int_type(c, T::eof()) && blank(T::to_char_type(c), s.__loc())) c = b->snextc();
                if (T::eq_int_type(c, T::eof())) err |= ios_base::eofbit;
            }
        } catch (...) { s.__set_quiet(ios_base::badbit); if (s.exceptions() & ios_base::badbit) throw; }
    }
    if (s.good() && err == ios_base::goodbit) _M_ok = true;
    else s.setstate(err | ios_base::failbit);
}

#define GUARDED(...) try { __VA_ARGS__ } catch (...) { this->__set_quiet(ios_base::badbit); if (this->exceptions() & ios_base::badbit) throw; }

/* ------------------------------------------------------------------ numbers.  The next character is looked at, and taken only if it fits. */
template<class C, class T> struct Scan {
    basic_streambuf<C, T> *b;
    typename T::int_type c;
    explicit Scan(basic_streambuf<C, T> *q) : b(q), c(q->sgetc()) {}
    bool end() const { return T::eq_int_type(c, T::eof()); }
    int now() const { if (end()) return -1; const C ch = T::to_char_type(c); return static_cast<unsigned long>(ch) < 128 ? static_cast<int>(ch) : 128; }       /* 128: no ASCII */
    void next() { c = b->snextc(); }
    C raw() const { return T::to_char_type(c); }
};
/* were the thousands separators where the grouping wants them?  sizes: digits per group, from the left */
static bool groups_ok(const string &g, const string &sizes)
{
    size_t gi = 0;
    for (size_t i = sizes.size(); i-- > 0; ) {
        const char want = g[gi];
        if (want <= 0 || want == CHAR_MAX) return i == 0;
        if (i ? sizes[i] != want : sizes[i] > want) return false;
        if (gi + 1 < g.size()) gi++;
    }
    return true;
}
template<class C, class T> static ios_base::iostate read_int(basic_istream<C, T> &s, unsigned long top, unsigned long low, bool is_signed, unsigned long &v, bool &neg)
{
    const ios_base::fmtflags bf = s.flags() & ios_base::basefield;
    unsigned base = bf == ios_base::oct ? 8 : bf == ios_base::hex ? 16 : bf == 0 ? 0 : 10;
    string groups, sizes;
    C sep = C();
    if (!s.__loc().__plain()) { const numpunct<C> &np = use_facet<numpunct<C>>(s.__loc()); groups = np.grouping(); sep = np.thousands_sep(); }
    Scan<C, T> in(s.rdbuf());
    neg = false;
    v = 0;
    if (in.now() == '-' || in.now() == '+') { neg = in.now() == '-'; in.next(); }
    bool digits = false, over = false;
    int group = 0;
    if ((base == 0 || base == 16) && in.now() == '0') {
        digits = true;
        group = 1;
        in.next();
        if ((in.now() | 32) == 'x') { base = 16; digits = false; group = 0; in.next(); }
        else if (base == 0) base = 8;
    } else if (base == 0) base = 10;
    const unsigned long most = neg && is_signed ? low : top;
    for (; ; in.next()) {
        const int c = in.now();
        if (!groups.empty() && !in.end() && in.raw() == sep) { if (!group) { digits = false; break; } sizes.push_back(static_cast<char>(group > 126 ? 126 : group)); group = 0; continue; }
        unsigned d;
        if (c >= '0' && c <= '9') d = static_cast<unsigned>(c - '0');
        else if (base == 16 && (c | 32) >= 'a' && (c | 32) <= 'f' && c > 0) d = static_cast<unsigned>((c | 32) - 'a' + 10);
        else break;
        if (d >= base) break;
        digits = true;
        group++;
        if (v > (most - d) / base) over = true;
        else v = v * base + d;
    }
    ios_base::iostate err = in.end() ? ios_base::eofbit : ios_base::goodbit;
    if (!digits) { v = 0; neg = false; err |= ios_base::failbit; }
    else if (over) { v = most; err |= ios_base::failbit; if (!is_signed) neg = false; }
    if (digits && !sizes.empty()) { sizes.push_back(static_cast<char>(group > 126 ? 126 : group)); if (!groups_ok(groups, sizes)) err |= ios_base::failbit; }
    return err;
}
template<class C, class T, class I> static void get_int(basic_istream<C, T> &s, I &out)
{
    typename basic_istream<C, T>::sentry ok(s);
    if (!ok) return;
    ios_base::iostate err = ios_base::goodbit;
    try {
        unsigned long v;
        bool neg;
        err = read_int(s, static_cast<unsigned long>(numeric_limits<I>::max()), static_cast<unsigned long>(numeric_limits<I>::max()) + 1, is_signed_v<I>, v, neg);
        out = static_cast<I>(neg ? -v : v);
    } catch (...) { s.__set_quiet(ios_base::badbit); if (s.exceptions() & ios_base::badbit) throw; }
    if (err) s.setstate(err);
}
template<class C, class T> basic_istream<C, T> &basic_istream<C, T>::operator>>(short &v) { get_int(*this, v); return *this; }
template<class C, class T> basic_istream<C, T> &basic_istream<C, T>::operator>>(unsigned short &v) { get_int(*this, v); return *this; }
template<class C, class T> basic_istream<C, T> &basic_istream<C, T>::operator>>(int &v) { get_int(*this, v); return *this; }
template<class C, class T> basic_istream<C, T> &basic_istream<C, T>::operator>>(unsigned &v) { get_int(*this, v); return *this; }
template<class C, class T> basic_istream<C, T> &basic_istream<C, T>::operator>>(long &v) { get_int(*this, v); return *this; }
template<class C, class T> basic_istream<C, T> &basic_istream<C, T>::operator>>(unsigned long &v) { get_int(*this, v); return *this; }
template<class C, class T> basic_istream<C, T> &basic_istream<C, T>::operator>>(long long &v) { get_int(*this, v); return *this; }
template<class C, class T> basic_istream<C, T> &basic_istream<C, T>::operator>>(unsigned long long &v) { get_int(*this, v); return *this; }
template<class C, class T> basic_istream<C, T> &basic_istream<C, T>::operator>>(void *&p)
{
    sentry ok(*this);
    if (!ok) return *this;
    ios_base::iostate err = ios_base::goodbit;
    unsigned long v = 0;
    bool neg = false;
    const ios_base::fmtflags old = this->setf(ios_base::hex, ios_base::basefield);
    GUARDED(err = read_int(*this, ~0UL, ~0UL, false, v, neg);)
    this->flags(old);
    p = reinterpret_cast<void *>(neg ? -v : v);
    if (err) this->setstate(err);
    return *this;
}
template<class C, class T> basic_istream<C, T> &basic_istream<C, T>::operator>>(bool &out)
{
    sentry ok(*this);
    if (!ok) return *this;
    ios_base::iostate err = ios_base::goodbit;
    GUARDED(
        if (!(this->flags() & ios_base::boolalpha)) {
            unsigned long v;
            bool neg;
            err = read_int(*this, ~0UL >> 1, 1UL << 63, true, v, neg);
            out = v != 0;
            if (v > 1 || neg) err |= ios_base::failbit;
        } else {
            /* one of the two names; both are followed as long as they fit */
            const numpunct<C> &np = use_facet<numpunct<C>>(this->_M_loc);
            const basic_string<C> t = np.truename(), f = np.falsename();
            bool can_t = true, can_f = true;
            size_t n = 0;
            Scan<C, T> in(this->rdbuf());
            for (; ; n++, in.next()) {
                if ((can_t && n == t.size() && (!can_f || f.size() == n)) || (can_f && n == f.size() && !can_t)) break;
                if (in.end()) { err |= ios_base::eofbit; break; }
                const bool nt = can_t && n < t.size() && t[n] == in.raw(), nf = can_f && n < f.size() && f[n] == in.raw();
                if (!nt && !nf) break;
                can_t = nt;
                can_f = nf;
            }
            if (can_t && n == t.size()) out = true;
            else { out = false; if (!(can_f && n == f.size() && n)) err |= ios_base::failbit; }
        }
    )
    if (err) this->setstate(err);
    return *this;
}
/* collects what a decimal number can look like, then the C library makes the number of it */
template<class C, class T, class F> static void get_real(basic_istream<C, T> &s, F &out)
{
    typename basic_istream<C, T>::sentry ok(s);
    if (!ok) return;
    ios_base::iostate err = ios_base::goodbit;
    try {
        string t, groups, sizes;
        C sep = C(), point = C('.');
        if (!s.__loc().__plain()) { const numpunct<C> &np = use_facet<numpunct<C>>(s.__loc()); groups = np.grouping(); sep = np.thousands_sep(); point = np.decimal_point(); }
        Scan<C, T> in(s.rdbuf());
        if (in.now() == '-' || in.now() == '+') { t.push_back(static_cast<char>(in.now())); in.next(); }
        bool digits = false, dot = false, exp = false, good = true;
        int group = 0;
        for (; !in.end(); in.next()) {
            const int c = in.now();
            if (in.raw() == point) { if (dot || exp) break; dot = true; if (!sizes.empty()) { sizes.push_back(static_cast<char>(group > 126 ? 126 : group)); group = -1; } t.push_back('.'); }
            else if (!groups.empty() && in.raw() == sep) { if (dot || exp) break; if (!group) { good = false; break; } sizes.push_back(static_cast<char>(group > 126 ? 126 : group)); group = 0; }
            else if (c >= '0' && c <= '9') { t.push_back(static_cast<char>(c)); if (!exp) digits = true; if (!dot && !exp) group++; }
            else if ((c | 32) == 'e' && !exp && digits) {
                exp = true;
                t.push_back('e');
                in.next();
                if (in.now() != '-' && in.now() != '+') { if (in.now() < '0' || in.now() > '9') break; }
                t.push_back(static_cast<char>(in.now()));
            } else break;
        }
        if (in.end()) err |= ios_base::eofbit;
        if (!sizes.empty() && group >= 0) sizes.push_back(static_cast<char>(group > 126 ? 126 : group));
        const char last = t.empty() ? 'e' : t.back();
        if (!digits || !good || last == 'e' || last == '-' || last == '+') { out = 0; err |= ios_base::failbit; }
        else {
            F v;
            if constexpr (is_same_v<F, float>) v = strtof(t.c_str(), nullptr);
            else if constexpr (is_same_v<F, double>) v = strtod(t.c_str(), nullptr);
            else v = strtold(t.c_str(), nullptr);
            if (v > numeric_limits<F>::max()) { v = numeric_limits<F>::max(); err |= ios_base::failbit; }
            else if (v < -numeric_limits<F>::max()) { v = -numeric_limits<F>::max(); err |= ios_base::failbit; }
            out = v;
            if (!sizes.empty() && !groups_ok(groups, sizes)) err |= ios_base::failbit;
        }
    } catch (...) { s.__set_quiet(ios_base::badbit); if (s.exceptions() & ios_base::badbit) throw; }
    if (err) s.setstate(err);
}
template<class C, class T> basic_istream<C, T> &basic_istream<C, T>::operator>>(float &v) { get_real(*this, v); return *this; }
template<class C, class T> basic_istream<C, T> &basic_istream<C, T>::operator>>(double &v) { get_real(*this, v); return *this; }
template<class C, class T> basic_istream<C, T> &basic_istream<C, T>::operator>>(long double &v) { get_real(*this, v); return *this; }

/* ------------------------------------------------------------------ texts */
template<class C, class T> basic_istream<C, T> &basic_istream<C, T>::operator>>(basic_streambuf<C, T> *to)
{
    ios_base::iostate err = ios_base::goodbit;
    sentry ok(*this);
    if (ok && to) {
        try {
            bool any = false;
            typename T::int_type c = this->rdbuf()->sgetc();
            for (; !T::eq_int_type(c, T::eof()); c = this->rdbuf()->snextc()) {
                if (T::eq_int_type(to->sputc(T::to_char_type(c)), T::eof())) break;
                any = true;
            }
            if (T::eq_int_type(c, T::eof())) err |= ios_base::eofbit;
            if (!any) err |= ios_base::failbit;
        } catch (...) { this->__set_quiet(ios_base::failbit); if (this->exceptions() & ios_base::failbit) throw; }
    } else if (!to) err |= ios_base::failbit;
    if (err) this->setstate(err);
    return *this;
}
template<class C, class T> basic_istream<C, T> &basic_istream<C, T>::__one(C &c)
{
    sentry ok(*this);
    if (ok) {
        ios_base::iostate err = ios_base::goodbit;
        GUARDED(const typename T::int_type i = this->rdbuf()->sbumpc(); if (T::eq_int_type(i, T::eof())) err |= ios_base::eofbit | ios_base::failbit; else c = T::to_char_type(i);)
        if (err) this->setstate(err);
    }
    return *this;
}
template<class C, class T> basic_istream<C, T> &basic_istream<C, T>::__word(C *s, streamsize n)
{
    ios_base::iostate err = ios_base::goodbit;
    streamsize k = 0;
    sentry ok(*this);
    if (ok) {
        GUARDED(
            if (this->width() > 0 && this->width() < n) n = this->width();
            basic_streambuf<C, T> *b = this->rdbuf();
            typename T::int_type c = b->sgetc();
            while (k < n - 1 && !T::eq_int_type(c, T::eof()) && !blank(T::to_char_type(c), this->_M_loc)) { s[k++] = T::to_char_type(c); c = b->snextc(); }
            if (k < n - 1 && T::eq_int_type(c, T::eof())) err |= ios_base::eofbit;
            s[k] = C();
            this->width(0);
        )
    }
    if (!k) { err |= ios_base::failbit; if (n > 0) s[0] = C(); }
    if (err) this->setstate(err);
    return *this;
}
template<class C, class T> basic_istream<C, T> &basic_istream<C, T>::__word(basic_string<C> &s)
{
    ios_base::iostate err = ios_base::goodbit;
    streamsize k = 0;
    sentry ok(*this);
    if (ok) {
        GUARDED(
            s.clear();
            const streamsize n = this->width() > 0 ? this->width() : numeric_limits<streamsize>::max();
            basic_streambuf<C, T> *b = this->rdbuf();
            for (;;) {
                const C *p = b->__next();
                const C *e = b->__stop();
                if (p == e) {
                    if (k == n) break;
                    const typename T::int_type c = b->sgetc();
                    if (T::eq_int_type(c, T::eof())) { err |= ios_base::eofbit; break; }
                    p = b->__next();
                    e = b->__stop();
                    if (p == e) {                           /* a buffer that gives one at a time */
                        if (blank(T::to_char_type(c), this->_M_loc)) break;
                        s.push_back(T::to_char_type(c));
                        k++;
                        b->sbumpc();
                        continue;
                    }
                }
                if (e - p > n - k) e = p + (n - k);
                const C *q = p;
                while (q != e && !blank(*q, this->_M_loc)) ++q;
                s.append(p, static_cast<size_t>(q - p));
                k += q - p;
                b->__skip(q - p);
                if (q != b->__stop() || k == n) break;
            }
            this->width(0);
        )
        if (!k) err |= ios_base::failbit;
    }
    if (err) this->setstate(err);
    return *this;
}
template<class C, class T> basic_istream<C, T> &basic_istream<C, T>::__line(basic_string<C> &s, C end)
{
    ios_base::iostate err = ios_base::goodbit;
    bool any = false;
    sentry ok(*this, true);
    if (ok) {
        GUARDED(
            s.clear();
            basic_streambuf<C, T> *b = this->rdbuf();
            for (;;) {
                const typename T::int_type c = b->sgetc();
                if (T::eq_int_type(c, T::eof())) { err |= ios_base::eofbit; break; }
                const C *p = b->__next();
                const C *e = b->__stop();
                any = true;
                if (p == e) {
                    b->sbumpc();
                    if (T::eq(T::to_char_type(c), end)) break;
                    s.push_back(T::to_char_type(c));
                    continue;
                }
                const C *q = T::find(p, static_cast<size_t>(e - p), end);
                s.append(p, static_cast<size_t>((q ? q : e) - p));
                b->__skip((q ? q + 1 : e) - p);
                if (q) break;
            }
        )
        if (!any) err |= ios_base::failbit;
    }
    if (err) this->setstate(err);
    return *this;
}
template<class C, class T> basic_istream<C, T> &basic_istream<C, T>::__spaces()
{
    sentry ok(*this, true);
    if (ok) {
        ios_base::iostate err = ios_base::goodbit;
        GUARDED(
            basic_streambuf<C, T> *b = this->rdbuf();
            typename T::int_type c = b->sgetc();
            while (!T::eq_int_type(c, T::eof()) && blank(T::to_char_type(c), this->_M_loc)) c = b->snextc();
            if (T::eq_int_type(c, T::eof())) err |= ios_base::eofbit;
        )
        if (err) this->setstate(err);
    }
    return *this;
}

/* ------------------------------------------------------------------ as they come */
template<class C, class T> typename T::int_type basic_istream<C, T>::get()
{
    typename T::int_type c = T::eof();
    _M_n = 0;
    ios_base::iostate err = ios_base::goodbit;
    sentry ok(*this, true);
    if (ok) {
        GUARDED(c = this->rdbuf()->sbumpc(); if (T::eq_int_type(c, T::eof())) err |= ios_base::eofbit; else _M_n = 1;)
    }
    if (!_M_n) err |= ios_base::failbit;
    if (err) this->setstate(err);
    return c;
}
template<class C, class T> basic_istream<C, T> &basic_istream<C, T>::get(C &c)
{
    const typename T::int_type i = get();
    if (!T::eq_int_type(i, T::eof())) c = T::to_char_type(i);
    return *this;
}
template<class C, class T> basic_istream<C, T> &basic_istream<C, T>::get(C *s, streamsize n, C end)
{
    _M_n = 0;
    ios_base::iostate err = ios_base::goodbit;
    sentry ok(*this, true);
    if (ok) {
        GUARDED(
            basic_streambuf<C, T> *b = this->rdbuf();
            typename T::int_type c = b->sgetc();
            while (_M_n + 1 < n && !T::eq_int_type(c, T::eof()) && !T::eq(T::to_char_type(c), end)) { *s++ = T::to_char_type(c); ++_M_n; c = b->snextc(); }
            if (T::eq_int_type(c, T::eof())) err |= ios_base::eofbit;
        )
    }
    if (n > 0) *s = C();
    if (!_M_n) err |= ios_base::failbit;
    if (err) this->setstate(err);
    return *this;
}
template<class C, class T> basic_istream<C, T> &basic_istream<C, T>::get(basic_streambuf<C, T> &to, C end)
{
    _M_n = 0;
    ios_base::iostate err = ios_base::goodbit;
    sentry ok(*this, true);
    if (ok) {
        GUARDED(
            basic_streambuf<C, T> *b = this->rdbuf();
            typename T::int_type c = b->sgetc();
            while (!T::eq_int_type(c, T::eof()) && !T::eq(T::to_char_type(c), end) && !T::eq_int_type(to.sputc(T::to_char_type(c)), T::eof())) { ++_M_n; c = b->snextc(); }
            if (T::eq_int_type(c, T::eof())) err |= ios_base::eofbit;
        )
    }
    if (!_M_n) err |= ios_base::failbit;
    if (err) this->setstate(err);
    return *this;
}
template<class C, class T> basic_istream<C, T> &basic_istream<C, T>::getline(C *s, streamsize n, C end)
{
    _M_n = 0;
    ios_base::iostate err = ios_base::goodbit;
    sentry ok(*this, true);
    if (ok) {
        GUARDED(
            basic_streambuf<C, T> *b = this->rdbuf();
            typename T::int_type c = b->sgetc();
            while (_M_n + 1 < n && !T::eq_int_type(c, T::eof()) && !T::eq(T::to_char_type(c), end)) { *s++ = T::to_char_type(c); ++_M_n; c = b->snextc(); }
            if (T::eq_int_type(c, T::eof())) err |= ios_base::eofbit;
            else if (T::eq(T::to_char_type(c), end)) { ++_M_n; b->sbumpc(); }
            else err |= ios_base::failbit;
        )
    }
    if (n > 0) *s = C();
    if (!_M_n) err |= ios_base::failbit;
    if (err) this->setstate(err);
    return *this;
}
template<class C, class T> basic_istream<C, T> &basic_istream<C, T>::ignore(streamsize n, int_type end)
{
    _M_n = 0;
    ios_base::iostate err = ios_base::goodbit;
    sentry ok(*this, true);
    if (ok && n > 0) {
        GUARDED(
            const bool all = n == numeric_limits<streamsize>::max();
            basic_streambuf<C, T> *b = this->rdbuf();
            while (all || _M_n < n) {
                const typename T::int_type c = b->sbumpc();
                if (T::eq_int_type(c, T::eof())) { err |= ios_base::eofbit; break; }
                if (_M_n < numeric_limits<streamsize>::max()) ++_M_n;
                if (T::eq_int_type(c, end)) break;
            }
        )
    }
    if (err) this->setstate(err);
    return *this;
}
template<class C, class T> typename T::int_type basic_istream<C, T>::peek()
{
    typename T::int_type c = T::eof();
    _M_n = 0;
    ios_base::iostate err = ios_base::goodbit;
    sentry ok(*this, true);
    if (ok) {
        GUARDED(c = this->rdbuf()->sgetc(); if (T::eq_int_type(c, T::eof())) err |= ios_base::eofbit;)
    }
    if (err) this->setstate(err);
    return c;
}
template<class C, class T> basic_istream<C, T> &basic_istream<C, T>::read(C *s, streamsize n)
{
    _M_n = 0;
    ios_base::iostate err = ios_base::goodbit;
    sentry ok(*this, true);
    if (ok) {
        GUARDED(_M_n = this->rdbuf()->sgetn(s, n); if (_M_n != n) err |= ios_base::eofbit | ios_base::failbit;)
    }
    if (err) this->setstate(err);
    return *this;
}
template<class C, class T> streamsize basic_istream<C, T>::readsome(C *s, streamsize n)
{
    _M_n = 0;
    ios_base::iostate err = ios_base::goodbit;
    sentry ok(*this, true);
    if (ok) {
        GUARDED(const streamsize k = this->rdbuf()->in_avail(); if (k > 0) _M_n = this->rdbuf()->sgetn(s, k < n ? k : n); else if (k == -1) err |= ios_base::eofbit;)
    }
    if (err) this->setstate(err);
    return _M_n;
}
template<class C, class T> basic_istream<C, T> &basic_istream<C, T>::putback(C c)
{
    _M_n = 0;
    this->clear(this->rdstate() & ~ios_base::eofbit);
    ios_base::iostate err = ios_base::goodbit;
    sentry ok(*this, true);
    if (ok) {
        GUARDED(if (T::eq_int_type(this->rdbuf()->sputbackc(c), T::eof())) err |= ios_base::badbit;)
    }
    if (err) this->setstate(err);
    return *this;
}
template<class C, class T> basic_istream<C, T> &basic_istream<C, T>::unget()
{
    _M_n = 0;
    this->clear(this->rdstate() & ~ios_base::eofbit);
    ios_base::iostate err = ios_base::goodbit;
    sentry ok(*this, true);
    if (ok) {
        GUARDED(if (T::eq_int_type(this->rdbuf()->sungetc(), T::eof())) err |= ios_base::badbit;)
    }
    if (err) this->setstate(err);
    return *this;
}
template<class C, class T> int basic_istream<C, T>::sync()
{
    int r = -1;
    ios_base::iostate err = ios_base::goodbit;
    sentry ok(*this, true);
    if (ok) {
        GUARDED(if (this->rdbuf()->pubsync() == -1) err |= ios_base::badbit; else r = 0;)
    }
    if (err) this->setstate(err);
    return r;
}
template<class C, class T> typename T::pos_type basic_istream<C, T>::tellg()
{
    pos_type p(off_type(-1));
    sentry ok(*this, true);
    if (ok) {
        GUARDED(p = this->rdbuf()->pubseekoff(0, ios_base::cur, ios_base::in);)
    }
    return p;
}
template<class C, class T> basic_istream<C, T> &basic_istream<C, T>::seekg(pos_type p)
{
    this->clear(this->rdstate() & ~ios_base::eofbit);
    ios_base::iostate err = ios_base::goodbit;
    sentry ok(*this, true);
    if (ok) {
        GUARDED(if (this->rdbuf()->pubseekpos(p, ios_base::in) == pos_type(off_type(-1))) err |= ios_base::failbit;)
    }
    if (err) this->setstate(err);
    return *this;
}
template<class C, class T> basic_istream<C, T> &basic_istream<C, T>::seekg(off_type o, ios_base::seekdir d)
{
    this->clear(this->rdstate() & ~ios_base::eofbit);
    ios_base::iostate err = ios_base::goodbit;
    sentry ok(*this, true);
    if (ok) {
        GUARDED(if (this->rdbuf()->pubseekoff(o, d, ios_base::in) == pos_type(off_type(-1))) err |= ios_base::failbit;)
    }
    if (err) this->setstate(err);
    return *this;
}
template class basic_istream<char>;
template class basic_istream<wchar_t>;
template class basic_iostream<char>;
template class basic_iostream<wchar_t>;

}
