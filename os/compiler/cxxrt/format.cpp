/* format.cpp -- std::format: the way through the format string, and how numbers and texts are written */
#include <charconv>
#include <cmath>
#include <format>
#include <locale>

namespace std {

format_error::~format_error() noexcept {}
void __throw_format_error(const char *why) { throw format_error(why); }
std::locale format_context::locale() const { return _M_l ? *_M_l : std::locale(); }

/* ------------------------------------------------------------------ the width of a text on the screen */
/* the next character of s (which is not empty) and how many bytes it has; wrong bytes count one by one, as 0xfffd */
static unsigned next(const char *p, const char *e, int &n) noexcept
{
    const unsigned char a = static_cast<unsigned char>(*p);
    n = 1;
    if (a < 0x80) return a;
    const int k = a >= 0xc2 && a < 0xe0 ? 2 : (a & 0xf0) == 0xe0 ? 3 : a >= 0xf0 && a < 0xf5 ? 4 : 0;
    if (!k || e - p < k) return 0xfffd;
    unsigned c = a & (0x7f >> k);
    for (int i = 1; i < k; i++) { if ((p[i] & 0xc0) != 0x80) return 0xfffd; c = c << 6 | (p[i] & 0x3f); }
    if ((k == 3 && (c < 0x800 || (c >= 0xd800 && c < 0xe000))) || (k == 4 && (c < 0x10000 || c > 0x10ffff))) return 0xfffd;
    n = k;
    return c;
}
struct Range { unsigned a, b; };
template<int N> static bool in(const Range (&r)[N], unsigned c) noexcept { for (const Range &x : r) if (c >= x.a && c <= x.b) return true; return false; }
/* marks that sit on the character before them: accents, joiners, variants, skin colours */
static const Range marks[] = {{0x300, 0x36f}, {0x483, 0x489}, {0x591, 0x5bd}, {0x5bf, 0x5bf}, {0x5c1, 0x5c2}, {0x5c4, 0x5c5}, {0x610, 0x61a}, {0x64b, 0x65f}, {0x670, 0x670}, {0x6d6, 0x6dc}, {0x93c, 0x93c}, {0x941, 0x948}, {0x94d, 0x94d}, {0xe31, 0xe31}, {0xe34, 0xe3a}, {0xe47, 0xe4e}, {0x1ab0, 0x1aff},
    {0x1dc0, 0x1dff}, {0x200c, 0x200d}, {0x20d0, 0x20ff}, {0x302a, 0x302f}, {0x3099, 0x309a}, {0xfe00, 0xfe0f}, {0xfe20, 0xfe2f}, {0x1f3fb, 0x1f3ff}, {0xe0100, 0xe01ef}};
/* those that take two places: Chinese, Japanese, Korean, pictures */
static const Range wide[] = {{0x1100, 0x115f}, {0x231a, 0x231b}, {0x2329, 0x232a}, {0x23e9, 0x23ec}, {0x23f0, 0x23f0}, {0x23f3, 0x23f3}, {0x25fd, 0x25fe}, {0x2614, 0x2615}, {0x2648, 0x2653}, {0x267f, 0x267f}, {0x2693, 0x2693}, {0x26a1, 0x26a1}, {0x26aa, 0x26ab}, {0x26bd, 0x26be}, {0x26c4, 0x26c5}, {0x26ce, 0x26ce},
    {0x26d4, 0x26d4}, {0x26ea, 0x26ea}, {0x26f2, 0x26f3}, {0x26f5, 0x26f5}, {0x26fa, 0x26fa}, {0x26fd, 0x26fd}, {0x2705, 0x2705}, {0x270a, 0x270b}, {0x2728, 0x2728}, {0x274c, 0x274c}, {0x274e, 0x274e}, {0x2753, 0x2755}, {0x2757, 0x2757}, {0x2795, 0x2797}, {0x27b0, 0x27b0}, {0x27bf, 0x27bf}, {0x2b1b, 0x2b1c}, {0x2b50, 0x2b50},
    {0x2b55, 0x2b55}, {0x2e80, 0x303e}, {0x3041, 0x33ff}, {0x3400, 0xa4c6}, {0xa960, 0xa97c}, {0xac00, 0xd7a3}, {0xf900, 0xfaff}, {0xfe10, 0xfe19}, {0xfe30, 0xfe6b}, {0xff01, 0xff60}, {0xffe0, 0xffe6}, {0x16fe0, 0x18df2}, {0x1aff0, 0x1b2fb}, {0x1f004, 0x1f004}, {0x1f0cf, 0x1f0cf}, {0x1f18e, 0x1f18e}, {0x1f191, 0x1f19a}, {0x1f200, 0x1f64f},
    {0x1f680, 0x1f6fc}, {0x1f7e0, 0x1f7f0}, {0x1f900, 0x1f9ff}, {0x1fa70, 0x1faff}, {0x20000, 0x3fffd}};
/* the bytes and the width of the first thing in a text: a character with all its marks */
static int unit(const char *p, const char *e, int &width) noexcept
{
    int n;
    const unsigned c = next(p, e, n);
    width = c < 0x300 ? 1 : in(wide, c) ? 2 : 1;
    if (c == '\r' && e - p > 1 && p[1] == '\n') return 2;
    bool joined = false;
    for (int k; p + n != e && static_cast<unsigned char>(p[n]) >= 0xc2; n += k) {
        const unsigned d = next(p + n, e, k);
        if (!joined && !in(marks, d)) break;
        joined = d == 0x200d;
    }
    return n;
}
int __fmt_width(string_view s) noexcept
{
    int sum = 0;
    const char *p = s.data(), *const e = p + s.size();
    while (p != e) {
        if (static_cast<unsigned char>(*p) < 0x80 && (p + 1 == e || static_cast<unsigned char>(p[1]) < 0x80)) { p++; sum++; continue; }
        int w;
        p += unit(p, e, w);
        sum += w;
    }
    return sum;
}

/* ------------------------------------------------------------------ writing */
static void fill(string &o, const __fmt_spec &f, int n)
{
    if (f.__fill_n == 1) o.append(static_cast<size_t>(n), f.__fill[0]); else while (n-- > 0) o.append(f.__fill, static_cast<size_t>(f.__fill_n));
}
void __fmt_pad(string &o, const __fmt_spec &f, string_view s, int width, char stands)
{
    const int pad = f.__width > width ? f.__width - width : 0;
    const char a = f.__align ? f.__align : stands;
    const int left = a == '<' ? 0 : a == '>' ? pad : pad / 2;
    if (left) fill(o, f, left);
    o.append(s.data(), s.size());
    if (pad > left) fill(o, f, pad - left);
}
static void upper(string &s, size_t from) { for (size_t i = from; i < s.size(); i++) if (s[i] >= 'a' && s[i] <= 'z') s[i] = static_cast<char>(s[i] - 32); }
/* s has a sign and 0x in its first `lead` characters, then `whole` digits before the point: groups and zeros go in between */
static void put_number(format_context &c, const __fmt_spec &f, string &s, size_t lead, size_t whole, bool zeros)
{
    if (f.__loc) {
        const std::locale l = c.locale();
        const numpunct<char> &p = use_facet<numpunct<char>>(l);
        const string g = p.grouping();
        if (lead + whole < s.size() && s[lead + whole] == '.') s[lead + whole] = p.decimal_point();
        size_t at = lead + whole, k = 0;
        while (k < g.size() && g[k] > 0 && g[k] != 127 && at > lead + static_cast<size_t>(g[k])) { at -= static_cast<size_t>(g[k]); s.insert(at, 1, p.thousands_sep()); if (k + 1 < g.size()) k++; }
    }
    if (zeros && f.__zero && !f.__align && static_cast<size_t>(f.__width) > s.size()) s.insert(lead, static_cast<size_t>(f.__width) - s.size(), '0');
    __fmt_pad(c.__text(), f, s, static_cast<int>(s.size()), '>');
}
static void put_int(format_context &c, const __fmt_spec &f, unsigned long v, bool neg)
{
    if (!f.__width && !f.__sign && !f.__alt && !f.__loc && (!f.__type || f.__type == 'd')) {        /* most of them */
        char b[24];
        c.__text().append(b, static_cast<size_t>(__put_int(b, b + sizeof b, v, neg, 10).ptr - b));
        return;
    }
    string s;
    if (neg) s = '-'; else if (f.__sign && f.__sign != '-') s = f.__sign;
    const char t = f.__type;
    const int base = t == 'b' || t == 'B' ? 2 : t == 'o' ? 8 : t == 'x' || t == 'X' ? 16 : 10;
    if (f.__alt && base != 10) { if (base != 8) { s += '0'; s += t; } else if (v) s += '0'; }
    const size_t lead = s.size();
    char b[72];
    s.append(b, static_cast<size_t>(__put_int(b, b + sizeof b, v, false, base).ptr - b));
    if (t == 'X') upper(s, lead);
    put_number(c, f, s, lead, s.size() - lead, true);
}
template<class T> static string digits(T v, bool plain, chars_format how, int prec)
{
    char b[128];
    to_chars_result r = plain ? to_chars(b, b + sizeof b, v) : prec < 0 ? to_chars(b, b + sizeof b, v, how) : to_chars(b, b + sizeof b, v, how, prec);
    if (r.ec == errc()) return string(b, r.ptr);
    string s;
    for (size_t room = 1024 + (prec > 0 ? static_cast<size_t>(prec) : 0);; room *= 2) {
        s.resize(room);
        char *p = s.data();
        r = plain ? to_chars(p, p + room, v) : prec < 0 ? to_chars(p, p + room, v, how) : to_chars(p, p + room, v, how, prec);
        if (r.ec == errc()) { s.resize(static_cast<size_t>(r.ptr - p)); return s; }
        if (room > (1ul << 31)) __throw_format_error("a number does not fit into the memory");
    }
}
template<class T> static void put_real(format_context &c, const __fmt_spec &f, T v)
{
    const char t = f.__type, low = static_cast<char>(t | 32);
    int prec = f.__prec;
    chars_format how = chars_format::general;
    bool plain = false;
    if (!t) plain = prec < 0;
    else if (low == 'a') how = chars_format::hex;
    else { how = low == 'e' ? chars_format::scientific : low == 'f' ? chars_format::fixed : chars_format::general; if (prec < 0) prec = 6; }
    string s = digits(v < 0 || signbit(v) ? -v : v, plain, how, prec);
    const bool finite = isfinite(v);
    if (f.__alt && finite) {                                /* there is always a point, and with g the zeros behind it stay */
        size_t e = s.find(low == 'a' ? 'p' : 'e');
        if (e == string::npos) e = s.size();
        if (s.find('.') == string::npos) s.insert(e++, 1, '.');
        if (low == 'g') {
            int have = 0;
            bool begun = false;
            for (size_t i = 0; i < e; i++) if (s[i] >= '0' && s[i] <= '9') { begun = begun || s[i] != '0'; have += begun; }
            if (v == 0) have = static_cast<int>(e) - 1;
            const int want = prec ? prec : 1;
            if (have < want) s.insert(e, static_cast<size_t>(want - have), '0');
        }
    }
    if (t && !(t & 32)) upper(s, 0);
    size_t whole = 0;
    while (whole < s.size() && s[whole] >= '0' && s[whole] <= '9') whole++;
    const size_t lead = signbit(v) || (f.__sign && f.__sign != '-');
    if (lead) s.insert(s.begin(), signbit(v) ? '-' : f.__sign);
    put_number(c, f, s, lead, whole, finite);
}
/* "..." with what cannot be seen written out */
static const Range unseen[] = {{0, 0x1f}, {0x7f, 0xa0}, {0xad, 0xad}, {0x600, 0x605}, {0x61c, 0x61c}, {0x6dd, 0x6dd}, {0x70f, 0x70f}, {0x1680, 0x1680}, {0x180e, 0x180e}, {0x2000, 0x200f}, {0x2028, 0x202f}, {0x205f, 0x206f}, {0x3000, 0x3000}, {0xd800, 0xf8ff}, {0xfeff, 0xfeff}, {0xfff0, 0xfffb}, {0xfffe, 0xffff},
    {0xe0001, 0xe007f}, {0xf0000, 0x10ffff}};
static string debug(string_view v, char quote)
{
    string s(1, quote);
    const char *p = v.data(), *const e = p + v.size();
    bool after = false;                                     /* the character before was written as it is: a mark can sit on it */
    while (p != e) {
        int n;
        const unsigned c = next(p, e, n);
        const bool wrong = c == 0xfffd && n == 1;
        const char *const q = c == '\t' ? "\\t" : c == '\n' ? "\\n" : c == '\r' ? "\\r" : c == '\\' ? "\\\\" : c == static_cast<unsigned char>(quote) ? (quote == '"' ? "\\\"" : "\\'") : nullptr;
        char b[16];
        if (q) { s += q; after = false; }
        else if (wrong) { s += "\\x{"; s.append(b, static_cast<size_t>(__put_int(b, b + sizeof b, static_cast<unsigned char>(*p), false, 16).ptr - b)); s += '}'; after = false; }
        else if (in(unseen, c) || (!after && in(marks, c))) { s += "\\u{"; s.append(b, static_cast<size_t>(__put_int(b, b + sizeof b, c, false, 16).ptr - b)); s += '}'; after = false; }
        else { s.append(p, static_cast<size_t>(n)); after = true; }
        p += n;
    }
    return s += quote;
}
static void put_text(format_context &c, const __fmt_spec &f, string_view s)
{
    if (f.__type == '?') {
        const string d = debug(s, '"');
        __fmt_spec g = f;
        g.__type = 0;
        put_text(c, g, d);
        return;
    }
    if (f.__prec >= 0) {                                    /* as much as has place */
        const char *p = s.data(), *const e = p + s.size();
        int have = 0, w;
        while (p != e) { const int n = unit(p, e, w); if (have + w > f.__prec) break; have += w; p += n; }
        __fmt_pad(c.__text(), f, string_view(s.data(), static_cast<size_t>(p - s.data())), have, '<');
    } else if (!f.__width) c.__text().append(s.data(), s.size());
    else __fmt_pad(c.__text(), f, s, __fmt_width(s), '<');
}
static void put_char(format_context &c, const __fmt_spec &f, char v)
{
    const string s = f.__type == '?' ? debug(string_view(&v, 1), '\'') : string(1, v);
    __fmt_pad(c.__text(), f, s, f.__type == '?' ? __fmt_width(s) : 1, '<');
}

void __fmt_resolve(__fmt_spec &f, const format_context &c)
{
    for (int k = 0; k < 2; k++) {
        const int id = k ? f.__prec_arg : f.__width_arg;
        if (id < 0) continue;
        const __format_arg a = c.arg(static_cast<size_t>(id));
        unsigned long v = 0;
        bool good = true;
        switch (a.__k) {
        case __format_arg::__int: good = a.__i >= 0; v = static_cast<unsigned long>(a.__i); break;
        case __format_arg::__uint: v = a.__u; break;
        case __format_arg::__long: good = a.__l >= 0; v = static_cast<unsigned long>(a.__l); break;
        case __format_arg::__ulong: v = a.__ul; break;
        default: good = false;
        }
        if (!good || v > 2147483647) __throw_format_error("a width or a precision has to be a whole number that is not negative");
        (k ? f.__prec : f.__width) = static_cast<int>(v);
        (k ? f.__prec_arg : f.__width_arg) = -1;
    }
}
void __fmt_put(format_context &c, const __fmt_spec &spec, const __format_arg &a)
{
    __fmt_spec f = spec;
    if (f.__width_arg >= 0 || f.__prec_arg >= 0) __fmt_resolve(f, c);
    switch (a.__k) {
    case __format_arg::__bool:
        if (f.__type && f.__type != 's') { put_int(c, f, a.__b, false); return; }
        if (f.__loc) { const std::locale l = c.locale(); const numpunct<char> &p = use_facet<numpunct<char>>(l); f.__type = 0; put_text(c, f, a.__b ? p.truename() : p.falsename()); return; }
        put_text(c, f, a.__b ? "true" : "false");
        return;
    case __format_arg::__char:
        if (f.__type && f.__type != 'c' && f.__type != '?') put_int(c, f, static_cast<unsigned char>(a.__c), false); else put_char(c, f, a.__c);
        return;
    case __format_arg::__int: case __format_arg::__long: {
        const long v = a.__k == __format_arg::__int ? a.__i : static_cast<long>(a.__l);
        if (f.__type == 'c') { if (v < -128 || v > 127) __throw_format_error("the number is no character"); put_char(c, f, static_cast<char>(v)); }
        else put_int(c, f, v < 0 ? -static_cast<unsigned long>(v) : static_cast<unsigned long>(v), v < 0);
        return;
    }
    case __format_arg::__uint: case __format_arg::__ulong: {
        const unsigned long v = a.__k == __format_arg::__uint ? a.__u : a.__ul;
        if (f.__type == 'c') { if (v > 127) __throw_format_error("the number is no character"); put_char(c, f, static_cast<char>(v)); }
        else put_int(c, f, v, false);
        return;
    }
    case __format_arg::__float: put_real(c, f, a.__f); return;
    case __format_arg::__double: put_real(c, f, a.__d); return;
    case __format_arg::__ldouble: put_real(c, f, a.__ld); return;
    case __format_arg::__cstr: if (!a.__s) __throw_format_error("a null pointer is no text"); put_text(c, f, a.__s); return;
    case __format_arg::__text: put_text(c, f, string_view(a.__t.__s, a.__t.__n)); return;
    case __format_arg::__ptr: {
        const bool big = f.__type == 'P';
        f.__type = big ? 'X' : 'x';
        f.__alt = true;
        put_int(c, f, reinterpret_cast<unsigned long>(a.__p), false);
        return;
    }
    case __format_arg::__none: case __format_arg::__handle: break;
    }
}

void __fmt_all(string &o, string_view f, const format_args &a, const std::locale *l)
{
    format_context c(o, a, l);
    format_parse_context pc(f, a.__size());
    const char *p = f.data(), *const e = p + f.size();
    while (p != e) {
        const char *q = p;
        while (q != e && *q != '{' && *q != '}') ++q;
        o.append(p, static_cast<size_t>(q - p));
        if (q == e) break;
        if (q + 1 != e && q[1] == *q) { o += *q; p = q + 2; continue; }        /* {{ and }} */
        if (*q == '}') __throw_format_error("there is a } without a {");
        p = q + 1;
        size_t id;
        if (p != e && *p >= '0' && *p <= '9') {
            const bool zero = *p == '0';
            const char *const b = p;
            id = static_cast<size_t>(__fmt_number(p, e));
            if (zero && p - b > 1) __throw_format_error("a value's number begins with 0");
            pc.check_arg_id(id);
        } else id = pc.next_arg_id();
        if (p == e || (*p != '}' && *p != ':')) __throw_format_error("there is a { without a }");
        if (*p == ':') ++p;
        pc.advance_to(p);
        const __format_arg v = a.get(id);
        if (v.__k == __format_arg::__handle) { v.__h.format(pc, c); p = pc.begin(); }
        else {
            static const unsigned char fits[] = {__ff_int, __ff_bool, __ff_char, __ff_int, __ff_int, __ff_int, __ff_int, __ff_real, __ff_real, __ff_real, __ff_str, __ff_str, __ff_ptr};
            __fmt_spec s;
            p = __fmt_parse(s, pc, static_cast<__fmt_for>(fits[v.__k]));
            __fmt_put(c, s, v);
        }
        if (p == e || *p != '}') __throw_format_error("there is a { without a }");
        ++p;
    }
}

}
