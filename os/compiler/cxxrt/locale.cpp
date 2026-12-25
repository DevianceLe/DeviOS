/* locale.cpp -- the two locales there are, and their facets.
 *
 * A locale is a counted table of facets; a facet's place in it is the number of its id.  Nothing here is ever ended:
 * the last static destructors of a program may still write to a stream. */
#include <locale>
#include <locale.h>
#include <stdlib.h>
#include <string.h>
#include <wctype.h>

namespace std {

struct __locale_data {
    int refs;
    bool plain;                         /* numbers as in C: no grouping, a point */
    bool same;                          /* no facets of the program: its name says all */
    size_t n;
    const locale::facet **f;            /* [id - 1] */
    char name[1];

    static __locale_data *make(const char *name, size_t n)
    {
        const size_t len = strlen(name);
        __locale_data *d = static_cast<__locale_data *>(::operator new(sizeof(__locale_data) + len));
        d->refs = 1;
        d->plain = d->same = true;
        d->n = n;
        d->f = new const locale::facet *[n]();
        memcpy(d->name, name, len + 1);
        return d;
    }
    void put(size_t i, const locale::facet *p)
    {
        if (p) __atomic_add_fetch(&p->_M_refs, 1, __ATOMIC_RELAXED);
        if (f[i]) drop(f[i]);
        f[i] = p;
    }
    static void drop(const locale::facet *p) { if (__atomic_sub_fetch(&p->_M_refs, 1, __ATOMIC_ACQ_REL) == 0) delete const_cast<locale::facet *>(p); }
    void hold() { __atomic_add_fetch(&refs, 1, __ATOMIC_RELAXED); }
    void drop()
    {
        if (__atomic_sub_fetch(&refs, 1, __ATOMIC_ACQ_REL)) return;
        for (size_t i = 0; i < n; i++) if (f[i]) drop(f[i]);
        delete[] f;
        ::operator delete(this);
    }
};

locale::facet::~facet() {}
size_t locale::id::__nr() const noexcept
{
    static size_t last;
    size_t n = __atomic_load_n(&_M_n, __ATOMIC_ACQUIRE);
    if (n) return n;
    const size_t mine = __atomic_add_fetch(&last, 1, __ATOMIC_RELAXED);
    return __atomic_compare_exchange_n(&_M_n, &n, mine, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) ? mine : n;
}

template<class C> locale::id ctype<C>::id;
template<class C> locale::id numpunct<C>::id;
template<class C> locale::id collate<C>::id;
template<class I, class E, class S> locale::id codecvt<I, E, S>::id;
locale::id ctype<char>::id;

namespace {
const char *const known[] = {"C", "POSIX", "C.UTF-8", "C.utf8", "en_US.UTF-8", "en_US.utf8", nullptr};
/* the name as it is kept, or null */
const char *find_name(const char *name)
{
    if (!name) return nullptr;
    if (!*name) {                       /* what the user of the machine wants; if we do not have that, "C" */
        const char *v = getenv("LC_ALL");
        if (!v || !*v) v = getenv("LC_CTYPE");
        if (!v || !*v) v = getenv("LANG");
        for (int i = 0; v && known[i]; i++) if (!strcmp(known[i], v)) return known[i];
        return "C";
    }
    for (int i = 0; known[i]; i++) if (!strcmp(known[i], name)) return i == 1 ? "C" : known[i];
    return nullptr;
}
bool is_us(const char *name) { return name[0] == 'e'; }

template<class F, class... A> void put(__locale_data *d, A... a) { d->put(F::id.__nr() - 1, new F(a..., size_t(1))); }
__locale_data *build(const char *name)
{
    const bool us = is_us(name);
    ctype<char>::id.__nr(); ctype<wchar_t>::id.__nr(); numpunct<char>::id.__nr(); numpunct<wchar_t>::id.__nr(); collate<char>::id.__nr(); collate<wchar_t>::id.__nr();
    codecvt<char, char, mbstate_t>::id.__nr(); codecvt<wchar_t, char, mbstate_t>::id.__nr(); codecvt<char16_t, char, mbstate_t>::id.__nr();
    size_t n = codecvt<char32_t, char, mbstate_t>::id.__nr();
    const size_t all[] = {ctype<char>::id.__nr(), ctype<wchar_t>::id.__nr(), numpunct<char>::id.__nr(), numpunct<wchar_t>::id.__nr(), collate<char>::id.__nr(), collate<wchar_t>::id.__nr(),
        codecvt<char, char, mbstate_t>::id.__nr(), codecvt<wchar_t, char, mbstate_t>::id.__nr(), codecvt<char16_t, char, mbstate_t>::id.__nr()};
    for (size_t i : all) if (i > n) n = i;
    __locale_data *d = __locale_data::make(name, n);
    put<ctype<char>>(d, static_cast<const ctype_base::mask *>(nullptr), false);
    put<ctype<wchar_t>>(d);
    put<numpunct<char>>(d, us);
    put<numpunct<wchar_t>>(d, us);
    put<collate<char>>(d);
    put<collate<wchar_t>>(d);
    put<codecvt<char, char, mbstate_t>>(d);
    put<codecvt<wchar_t, char, mbstate_t>>(d);
    put<codecvt<char16_t, char, mbstate_t>>(d);
    put<codecvt<char32_t, char, mbstate_t>>(d);
    d->plain = !us;
    return d;
}
__locale_data *classic_data() { static __locale_data *d = build("C"); return d; }
__locale_data *us_data() { static __locale_data *d = build("en_US.UTF-8"); return d; }
__locale_data *global_data;             /* null: the classic one */
__locale_data *named(const char *name)
{
    const char *k = find_name(name);
    if (!k) __throw_runtime_error("locale: there is no locale of this name");
    __locale_data *d = is_us(k) ? us_data() : classic_data();
    if (strcmp(d->name, k)) {           /* the same data under another name */
        __locale_data *e = __locale_data::make(k, d->n);
        e->plain = d->plain;
        for (size_t i = 0; i < d->n; i++) e->put(i, d->f[i]);
        return e;
    }
    d->hold();
    return d;
}
}

bool __us_numbers(const char *name)
{
    const char *k = find_name(name);
    if (!k) __throw_runtime_error("locale: there is no locale of this name");
    return is_us(k);
}

locale::locale() noexcept
{
    __locale_data *g = __atomic_load_n(&global_data, __ATOMIC_ACQUIRE);
    _M_d = g ? g : classic_data();
    _M_d->hold();
}
locale::locale(const locale &l) noexcept : _M_d(l._M_d) { _M_d->hold(); }
locale::locale(const char *name) : _M_d(named(name)) {}
locale::locale(const locale &a, const locale &b, category c)
{
    if ((c & all) == none) { _M_d = a._M_d; _M_d->hold(); return; }
    if ((c & all) == all) { _M_d = b._M_d; _M_d->hold(); return; }
    const size_t n = a._M_d->n > b._M_d->n ? a._M_d->n : b._M_d->n;
    _M_d = __locale_data::make(!strcmp(a._M_d->name, b._M_d->name) ? a._M_d->name : "*", n);
    for (size_t i = 0; i < a._M_d->n; i++) _M_d->put(i, a._M_d->f[i]);
    struct { size_t nr; category c; } from[] = {{std::ctype<char>::id.__nr(), ctype}, {std::ctype<wchar_t>::id.__nr(), ctype}, {numpunct<char>::id.__nr(), numeric}, {numpunct<wchar_t>::id.__nr(), numeric},
        {std::collate<char>::id.__nr(), collate}, {std::collate<wchar_t>::id.__nr(), collate}, {codecvt<char, char, mbstate_t>::id.__nr(), ctype}, {codecvt<wchar_t, char, mbstate_t>::id.__nr(), ctype}};
    for (auto &f : from) if ((c & f.c) && b.__get(f.nr)) _M_d->put(f.nr - 1, b.__get(f.nr));
    _M_d->plain = c & numeric ? b._M_d->plain : a._M_d->plain;
    _M_d->same = a._M_d->same && b._M_d->same && _M_d->name[0] != '*';
}
locale::locale(const locale &a, const char *name, category c) : locale(a, locale(name), c) {}
locale::locale(const locale &l, const facet *f, size_t nr)
{
    if (!f) { _M_d = l._M_d; _M_d->hold(); return; }
    _M_d = __locale_data::make("*", l._M_d->n > nr ? l._M_d->n : nr);
    for (size_t i = 0; i < l._M_d->n; i++) _M_d->put(i, l._M_d->f[i]);
    _M_d->put(nr - 1, f);
    _M_d->plain = l._M_d->plain && nr != numpunct<char>::id.__nr() && nr != numpunct<wchar_t>::id.__nr();
    _M_d->same = false;
}
locale::~locale() { _M_d->drop(); }
const locale &locale::operator=(const locale &l) noexcept { l._M_d->hold(); _M_d->drop(); _M_d = l._M_d; return *this; }
string locale::name() const { return _M_d->name; }
bool locale::operator==(const locale &l) const { return _M_d == l._M_d || (_M_d->same && l._M_d->same && !strcmp(_M_d->name, l._M_d->name)); }
locale locale::global(const locale &l)
{
    l._M_d->hold();
    __locale_data *old = __atomic_exchange_n(&global_data, l._M_d, __ATOMIC_ACQ_REL);
    if (!old) { old = classic_data(); old->hold(); }
    if (l._M_d->name[0] != '*') setlocale(LC_ALL, l._M_d->name);
    return locale(old);
}
const locale &locale::classic()
{
    alignas(locale) static char room[sizeof(locale)];
    static locale *l = [] { classic_data()->hold(); return ::new (static_cast<void *>(room)) locale(classic_data()); }();
    return *l;
}
const locale::facet *locale::__get(size_t nr) const noexcept { return nr && nr <= _M_d->n ? _M_d->f[nr - 1] : nullptr; }
bool locale::__plain() const noexcept { return _M_d->plain; }
bool locale::__before(const char *a, const char *enda, const char *b, const char *endb) const { return use_facet<std::collate<char>>(*this).compare(a, enda, b, endb) < 0; }
bool locale::__before(const wchar_t *a, const wchar_t *enda, const wchar_t *b, const wchar_t *endb) const { return use_facet<std::collate<wchar_t>>(*this).compare(a, enda, b, endb) < 0; }

/* ------------------------------------------------------------------ ctype */
namespace {
struct Table {
    ctype_base::mask t[256];
    constexpr Table() : t()
    {
        for (int c = 0; c < 128; c++) {
            unsigned m = 0;
            if (c >= 'A' && c <= 'Z') m |= ctype_base::upper | ctype_base::alpha;
            if (c >= 'a' && c <= 'z') m |= ctype_base::lower | ctype_base::alpha;
            if (c >= '0' && c <= '9') m |= ctype_base::digit | ctype_base::xdigit;
            if ((c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f')) m |= ctype_base::xdigit;
            if (c == ' ' || (c >= 9 && c <= 13)) m |= ctype_base::space;
            if (c == ' ' || c == 9) m |= ctype_base::blank;
            if (c < 32 || c == 127) m |= ctype_base::cntrl; else m |= ctype_base::print;
            if (c > 32 && c < 127 && !(m & ctype_base::alnum)) m |= ctype_base::punct;
            t[c] = static_cast<ctype_base::mask>(m);
        }
    }
};
constexpr Table the_table;
unsigned wide_mask(wint_t c)
{
    unsigned m = 0;
    if (iswupper(c)) m |= ctype_base::upper;
    if (iswlower(c)) m |= ctype_base::lower;
    if (iswalpha(c)) m |= ctype_base::alpha;
    if (iswdigit(c)) m |= ctype_base::digit;
    if (iswxdigit(c)) m |= ctype_base::xdigit;
    if (iswspace(c)) m |= ctype_base::space;
    if (iswblank(c)) m |= ctype_base::blank;
    if (iswcntrl(c)) m |= ctype_base::cntrl;
    if (iswprint(c)) m |= ctype_base::print;
    if (iswpunct(c)) m |= ctype_base::punct;
    return m;
}
}
const ctype_base::mask *ctype<char>::classic_table() noexcept { return the_table.t; }
ctype<char>::~ctype() { if (_M_own) delete[] _M_t; }
char ctype<char>::do_toupper(char c) const { return c >= 'a' && c <= 'z' ? c - 32 : c; }
const char *ctype<char>::do_toupper(char *a, const char *b) const { for (; a != b; ++a) *a = do_toupper(*a); return b; }
char ctype<char>::do_tolower(char c) const { return c >= 'A' && c <= 'Z' ? c + 32 : c; }
const char *ctype<char>::do_tolower(char *a, const char *b) const { for (; a != b; ++a) *a = do_tolower(*a); return b; }
char ctype<char>::do_widen(char c) const { return c; }
const char *ctype<char>::do_widen(const char *a, const char *b, char *to) const { memcpy(to, a, b - a); return b; }
char ctype<char>::do_narrow(char c, char) const { return c; }
const char *ctype<char>::do_narrow(const char *a, const char *b, char, char *to) const { memcpy(to, a, b - a); return b; }

template<class C> ctype<C>::~ctype() {}
template<class C> bool ctype<C>::do_is(mask m, C c) const { return (wide_mask(c) & m) != 0; }
template<class C> const C *ctype<C>::do_is(const C *a, const C *b, mask *v) const { for (; a != b; ++a) *v++ = static_cast<mask>(wide_mask(*a)); return b; }
template<class C> const C *ctype<C>::do_scan_is(mask m, const C *a, const C *b) const { while (a != b && !do_is(m, *a)) ++a; return a; }
template<class C> const C *ctype<C>::do_scan_not(mask m, const C *a, const C *b) const { while (a != b && do_is(m, *a)) ++a; return a; }
template<class C> C ctype<C>::do_toupper(C c) const { return static_cast<C>(towupper(c)); }
template<class C> const C *ctype<C>::do_toupper(C *a, const C *b) const { for (; a != b; ++a) *a = do_toupper(*a); return b; }
template<class C> C ctype<C>::do_tolower(C c) const { return static_cast<C>(towlower(c)); }
template<class C> const C *ctype<C>::do_tolower(C *a, const C *b) const { for (; a != b; ++a) *a = do_tolower(*a); return b; }
template<class C> C ctype<C>::do_widen(char c) const { return static_cast<C>(static_cast<unsigned char>(c)); }
template<class C> const char *ctype<C>::do_widen(const char *a, const char *b, C *to) const { for (; a != b; ++a) *to++ = do_widen(*a); return b; }
template<class C> char ctype<C>::do_narrow(C c, char d) const { return static_cast<unsigned>(c) < 128 ? static_cast<char>(c) : d; }
template<class C> const C *ctype<C>::do_narrow(const C *a, const C *b, char d, char *to) const { for (; a != b; ++a) *to++ = do_narrow(*a, d); return b; }
template class ctype<wchar_t>;

/* ------------------------------------------------------------------ numpunct */
template<class C> numpunct<C>::~numpunct() {}
template<class C> C numpunct<C>::do_decimal_point() const { return C('.'); }
template<class C> C numpunct<C>::do_thousands_sep() const { return C(','); }
template<class C> string numpunct<C>::do_grouping() const { return _M_us ? "\3" : ""; }
template<class C> basic_string<C> numpunct<C>::do_truename() const { const char *s = "true"; return basic_string<C>(s, s + 4); }
template<class C> basic_string<C> numpunct<C>::do_falsename() const { const char *s = "false"; return basic_string<C>(s, s + 5); }
template class numpunct<char>;
template class numpunct<wchar_t>;

/* ------------------------------------------------------------------ collate: the order of the codes */
template<class C> collate<C>::~collate() {}
template<class C> int collate<C>::do_compare(const C *a, const C *enda, const C *b, const C *endb) const
{
    const size_t na = enda - a, nb = endb - b;
    const int r = char_traits<C>::compare(a, b, na < nb ? na : nb);
    return r < 0 ? -1 : r > 0 ? 1 : na < nb ? -1 : na > nb ? 1 : 0;
}
template<class C> basic_string<C> collate<C>::do_transform(const C *a, const C *b) const { return basic_string<C>(a, b); }
template<class C> long collate<C>::do_hash(const C *a, const C *b) const { unsigned long h = 5381; for (; a != b; ++a) h = h * 33 + static_cast<unsigned long>(*a); return static_cast<long>(h); }
template class collate<char>;
template class collate<wchar_t>;

/* ------------------------------------------------------------------ codecvt: UTF-8 */
namespace {
/* one character out of UTF-8.  > 0: its bytes; 0: not all there; -1: wrong */
int get8(const char *f, const char *fe, char32_t &c)
{
    const unsigned char a = static_cast<unsigned char>(*f);
    if (a < 0x80) { c = a; return 1; }
    const int n = a >= 0xc2 && a < 0xe0 ? 2 : a >= 0xe0 && a < 0xf0 ? 3 : a >= 0xf0 && a < 0xf5 ? 4 : 0;
    if (!n) return -1;
    c = a & (0x7f >> n);
    for (int i = 1; i < n; i++) {
        if (f + i == fe) return 0;
        const unsigned char b = static_cast<unsigned char>(f[i]);
        if ((b & 0xc0) != 0x80) return -1;
        if (i == 1 && ((a == 0xe0 && b < 0xa0) || (a == 0xed && b >= 0xa0) || (a == 0xf0 && b < 0x90) || (a == 0xf4 && b >= 0x90))) return -1;
        c = c << 6 | (b & 0x3f);
    }
    return n;
}
int put8(char32_t c, char *t, char *te)
{
    if (c > 0x10ffff || (c >= 0xd800 && c < 0xe000)) return -1;
    const int n = c < 0x80 ? 1 : c < 0x800 ? 2 : c < 0x10000 ? 3 : 4;
    if (te - t < n) return 0;
    if (n == 1) { *t = static_cast<char>(c); return 1; }
    for (int i = n - 1; i > 0; i--) { t[i] = static_cast<char>(0x80 | (c & 0x3f)); c >>= 6; }
    *t = static_cast<char>((0xff00 >> n) | c);
    return n;
}
}
template<class I, class E, class S> codecvt<I, E, S>::~codecvt() {}
template<class I, class E, class S> codecvt_base::result codecvt<I, E, S>::do_out(S &, const I *f, const I *fe, const I *&fn, E *t, E *te, E *&tn) const
{
    result r = ok;
    if constexpr (is_same_v<I, E>) r = noconv;
    else while (f != fe) {
        char32_t c = static_cast<char32_t>(*f);
        int used = 1;
        if constexpr (sizeof(I) == 2) if (c >= 0xd800 && c < 0xdc00) {
            if (f + 1 == fe) { r = partial; break; }
            if (f[1] < 0xdc00 || f[1] >= 0xe000) { r = error; break; }
            c = 0x10000 + ((c - 0xd800) << 10) + (f[1] - 0xdc00);
            used = 2;
        }
        const int n = put8(c, t, te);
        if (n <= 0) { r = n ? error : partial; break; }
        f += used;
        t += n;
    }
    fn = f;
    tn = t;
    return r;
}
template<class I, class E, class S> codecvt_base::result codecvt<I, E, S>::do_in(S &, const E *f, const E *fe, const E *&fn, I *t, I *te, I *&tn) const
{
    result r = ok;
    if constexpr (is_same_v<I, E>) r = noconv;
    else while (f != fe) {
        char32_t c;
        const int n = get8(f, fe, c);
        if (n <= 0) { r = n ? error : partial; break; }
        if constexpr (sizeof(I) == 2) if (c >= 0x10000) {
            if (te - t < 2) { r = partial; break; }
            c -= 0x10000;
            *t++ = static_cast<I>(0xd800 + (c >> 10));
            *t++ = static_cast<I>(0xdc00 + (c & 0x3ff));
            f += n;
            continue;
        }
        if (t == te) { r = partial; break; }
        *t++ = static_cast<I>(c);
        f += n;
    }
    fn = f;
    tn = t;
    return r;
}
template<class I, class E, class S> codecvt_base::result codecvt<I, E, S>::do_unshift(S &, E *t, E *, E *&tn) const { tn = t; return noconv; }
template<class I, class E, class S> int codecvt<I, E, S>::do_encoding() const noexcept { return is_same_v<I, E> ? 1 : 0; }
template<class I, class E, class S> bool codecvt<I, E, S>::do_always_noconv() const noexcept { return is_same_v<I, E>; }
template<class I, class E, class S> int codecvt<I, E, S>::do_length(S &, const E *f, const E *fe, size_t max) const
{
    if constexpr (is_same_v<I, E>) return static_cast<int>(static_cast<size_t>(fe - f) < max ? static_cast<size_t>(fe - f) : max);
    else {
        const E *p = f;
        while (p != fe && max) {
            char32_t c;
            const int n = get8(p, fe, c);
            if (n <= 0) break;
            const size_t units = sizeof(I) == 2 && c >= 0x10000 ? 2 : 1;
            if (units > max) break;
            max -= units;
            p += n;
        }
        return static_cast<int>(p - f);
    }
}
template<class I, class E, class S> int codecvt<I, E, S>::do_max_length() const noexcept { return is_same_v<I, E> ? 1 : 4; }
template class codecvt<char, char, mbstate_t>;
template class codecvt<wchar_t, char, mbstate_t>;
template class codecvt<char16_t, char, mbstate_t>;
template class codecvt<char32_t, char, mbstate_t>;

}
