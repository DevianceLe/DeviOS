/* timefmt.cpp -- put_time and get_time of <iomanip> */
#include <iomanip>
#include <string.h>
#include <wchar.h>
#include <wctype.h>

namespace std {

template<class C, class F> static basic_string<C> text(const tm *t, const C *f, F fmt)
{
    /* one character more, so that an empty text and "too long" are not the same */
    basic_string<C> g(1, C('x')), r;
    g += f;
    for (size_t n = 128; ; n *= 2) {
        r.resize(n);
        const size_t k = fmt(&r[0], n, g.c_str(), t);
        if (k) { r.resize(k); r.erase(0, 1); return r; }
        if (n > 1 << 20) return {};
    }
}
string __time_text(const tm *t, const char *f) { return text(t, f, strftime); }
wstring __time_text(const tm *t, const wchar_t *f) { return text(t, f, wcsftime); }

namespace {
const char *const months[] = {"January", "February", "March", "April", "May", "June", "July", "August", "September", "October", "November", "December"};
const char *const days[] = {"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"};
const int before[] = {0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334};

template<class C> struct Reader {
    using T = char_traits<C>;
    basic_streambuf<C> *b;
    tm *t;
    bool bad = false, end = false, pm = false, have12 = false, have_y = false, have_m = false, have_d = false, have_c = false, have_yy = false;
    int century = 0, yy = 0;

    int now() { const typename T::int_type c = b->sgetc(); if (T::eq_int_type(c, T::eof())) { end = true; return -1; } const C ch = T::to_char_type(c); return static_cast<unsigned long>(ch) < 128 ? static_cast<int>(ch) : 128; }
    void next() { b->sbumpc(); }
    static int low(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }
    void spaces() { for (int c = now(); c == ' ' || (c >= 9 && c <= 13); c = now()) next(); }
    int number(int from, int to, int digits)
    {
        int v = 0, n = 0;
        for (; n < digits; n++) { const int c = now(); if (c < '0' || c > '9') break; v = v * 10 + c - '0'; if (v > to) break; next(); }
        if (!n || v < from || v > to) bad = true;
        return v;
    }
    /* one of the names, whole or its first three letters */
    int name(const char *const *names, int n)
    {
        char s[16];
        int k = 0;
        for (;;) {
            const int c = low(now());
            bool fits = false;
            for (int i = 0; i < n && c > 0 && k < 15; i++) {
                bool same = names[i][k] != 0;
                for (int j = 0; j < k && same; j++) same = low(names[i][j]) == s[j];
                if (same && low(names[i][k]) == c) fits = true;
            }
            if (!fits) break;
            s[k++] = static_cast<char>(c);
            next();
        }
        for (int i = 0; i < n; i++) {
            bool same = k > 0;
            for (int j = 0; j < k && same; j++) same = low(names[i][j]) == s[j];
            if (same && (k == 3 || !names[i][k])) return i;
        }
        bad = true;
        return 0;
    }
    void parts(const char *f) { for (; *f && !bad; f++) if (*f == '%') one(*++f); else letter(*f); }
    void letter(int want) { if (want == ' ') { spaces(); return; } if (low(now()) != low(want)) bad = true; else next(); }
    void one(int f)
    {
        switch (f) {
        case 'a': case 'A': { const int v = name(days, 7); if (!bad) t->tm_wday = v; break; }
        case 'b': case 'B': case 'h': { const int v = name(months, 12); if (!bad) { t->tm_mon = v; have_m = true; } break; }
        case 'c': parts("%a %b %e %H:%M:%S %Y"); break;
        case 'C': { const int v = number(0, 99, 2); if (!bad) { century = v; have_c = true; } break; }
        case 'd': case 'e': { spaces(); const int v = number(1, 31, 2); if (!bad) { t->tm_mday = v; have_d = true; } break; }
        case 'D': case 'x': parts("%m/%d/%y"); break;
        case 'F': parts("%Y-%m-%d"); break;
        case 'H': { const int v = number(0, 23, 2); if (!bad) { t->tm_hour = v; have12 = false; } break; }
        case 'I': { const int v = number(1, 12, 2); if (!bad) { t->tm_hour = v % 12; have12 = true; } break; }
        case 'j': { const int v = number(1, 366, 3); if (!bad) t->tm_yday = v - 1; break; }
        case 'm': { const int v = number(1, 12, 2); if (!bad) { t->tm_mon = v - 1; have_m = true; } break; }
        case 'M': { const int v = number(0, 59, 2); if (!bad) t->tm_min = v; break; }
        case 'n': case 't': spaces(); break;
        case 'p': { const int c = low(now()); if (c != 'a' && c != 'p') { bad = true; break; } next(); if (low(now()) != 'm') { bad = true; break; } next(); pm = c == 'p'; break; }
        case 'r': parts("%I:%M:%S %p"); break;
        case 'R': parts("%H:%M"); break;
        case 'S': { const int v = number(0, 60, 2); if (!bad) t->tm_sec = v; break; }
        case 'T': case 'X': parts("%H:%M:%S"); break;
        case 'u': { const int v = number(1, 7, 1); if (!bad) t->tm_wday = v % 7; break; }
        case 'w': { const int v = number(0, 6, 1); if (!bad) t->tm_wday = v; break; }
        case 'U': case 'W': number(0, 53, 2); break;
        case 'y': { const int v = number(0, 99, 2); if (!bad) { yy = v; have_yy = true; t->tm_year = v < 69 ? v + 100 : v; have_y = true; } break; }
        case 'Y': { const int v = number(0, 9999, 4); if (!bad) { t->tm_year = v - 1900; have_y = true; have_c = have_yy = false; } break; }
        case '%': letter('%'); break;
        default: bad = true;
        }
    }
    void finish()
    {
        if (have12 && pm) t->tm_hour += 12;
        if (have_c) { t->tm_year = (century - 19) * 100 + (have_yy ? yy : 0); have_y = true; }
        if (have_y && have_m && have_d) {
            const int y = t->tm_year + 1900;
            const bool leap = (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
            t->tm_yday = before[t->tm_mon] + t->tm_mday - 1 + (leap && t->tm_mon > 1);
            const int p = y - 1;
            t->tm_wday = (p * 365 + p / 4 - p / 100 + p / 400 + t->tm_yday + 1) % 7;
        }
    }
};
template<class C> void scan(basic_istream<C> &s, tm *t, const C *f)
{
    typename basic_istream<C>::sentry ok(s);
    if (!ok) return;
    ios_base::iostate err = ios_base::goodbit;
    try {
        Reader<C> r;
        r.b = s.rdbuf();
        r.t = t;
        for (; *f && !r.bad && r.now() != -1; ++f) {
            if (*f == C('%') && f[1]) { ++f; if ((*f == C('E') || *f == C('O')) && f[1]) ++f; r.one(static_cast<unsigned long>(*f) < 128 ? static_cast<int>(*f) : 0); }
            else if (*f == C(' ') || (*f >= C(9) && *f <= C(13))) r.spaces();
            else r.letter(static_cast<unsigned long>(*f) < 128 ? static_cast<int>(*f) : 128);
        }
        if (!r.bad) { r.finish(); r.now(); }
        if (r.bad) err |= ios_base::failbit;
        if (r.end) err |= ios_base::eofbit;
    } catch (...) { s.__set_quiet(ios_base::badbit); if (s.exceptions() & ios_base::badbit) throw; }
    if (err) s.setstate(err);
}
}
void __scan_time(istream &s, tm *t, const char *f) { scan(s, t, f); }
void __scan_time(wistream &s, tm *t, const wchar_t *f) { scan(s, t, f); }

}
