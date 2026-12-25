/* path.cpp -- std::filesystem::path: only text, no files */
#include <filesystem>
#include <iomanip>
#include <istream>
#include <ostream>
#include <vector>

namespace std {
namespace filesystem {

/* ------------------------------------------------------------------ other characters */
static void add(std::string &s, char32_t c)
{
    if (c < 0x80) s += static_cast<char>(c);
    else if (c < 0x800) { s += static_cast<char>(0xc0 | c >> 6); s += static_cast<char>(0x80 | (c & 63)); }
    else if (c < 0x10000) { s += static_cast<char>(0xe0 | c >> 12); s += static_cast<char>(0x80 | (c >> 6 & 63)); s += static_cast<char>(0x80 | (c & 63)); }
    else { s += static_cast<char>(0xf0 | c >> 18); s += static_cast<char>(0x80 | (c >> 12 & 63)); s += static_cast<char>(0x80 | (c >> 6 & 63)); s += static_cast<char>(0x80 | (c & 63)); }
}
[[noreturn]] static void wrong() { __throw_system_error(EILSEQ, "std::filesystem::path: these are no characters"); }
template<class C> static std::string to8(const C *p, size_t n)
{
    std::string s;
    for (size_t i = 0; i < n; i++) {
        char32_t c = static_cast<char32_t>(p[i]);
        if (sizeof(C) == 2 && c >= 0xd800 && c < 0xdc00 && i + 1 < n && p[i + 1] >= 0xdc00 && p[i + 1] < 0xe000) c = 0x10000 + ((c - 0xd800) << 10) + (static_cast<char32_t>(p[++i]) - 0xdc00);
        if (c > 0x10ffff || (c >= 0xd800 && c < 0xe000)) wrong();
        add(s, c);
    }
    return s;
}
std::string __path_text(const wchar_t *p, size_t n) { return to8(p, n); }
std::string __path_text(const char16_t *p, size_t n) { return to8(p, n); }
std::string __path_text(const char32_t *p, size_t n) { return to8(p, n); }
template<class C> static basic_string<C> from8(const std::string &s)
{
    basic_string<C> r;
    for (size_t i = 0; i < s.size();) {
        const unsigned char a = static_cast<unsigned char>(s[i]);
        const size_t k = a < 0x80 ? 1 : a >= 0xc2 && a < 0xe0 ? 2 : (a & 0xf0) == 0xe0 ? 3 : a >= 0xf0 && a < 0xf5 ? 4 : 0;
        if (!k || s.size() - i < k) wrong();
        char32_t c = k == 1 ? a : a & (0x7fu >> k);
        for (size_t j = 1; j < k; j++) { if ((s[i + j] & 0xc0) != 0x80) wrong(); c = c << 6 | static_cast<char32_t>(s[i + j] & 0x3f); }
        if ((k == 3 && (c < 0x800 || (c >= 0xd800 && c < 0xe000))) || (k == 4 && (c < 0x10000 || c > 0x10ffff))) wrong();
        if (sizeof(C) == 2 && c > 0xffff) { r += static_cast<C>(0xd800 + ((c - 0x10000) >> 10)); r += static_cast<C>(0xdc00 + ((c - 0x10000) & 0x3ff)); } else r += static_cast<C>(c);
        i += k;
    }
    return r;
}
std::wstring path::wstring() const { return from8<wchar_t>(_M_s); }
std::u16string path::u16string() const { return from8<char16_t>(_M_s); }
std::u32string path::u32string() const { return from8<char32_t>(_M_s); }

/* ------------------------------------------------------------------ the parts.  A part begins at 0 (the root, or the first name), at a name,
 * or at size() (the empty name behind a / at the end); the end is size() + 1. */
static size_t skip(const std::string &s, size_t i) { while (i < s.size() && s[i] == '/') i++; return i; }
static size_t name_end(const std::string &s, size_t i) { while (i < s.size() && s[i] != '/') i++; return i; }
static size_t first(const std::string &s) { return s.empty() ? 1 : 0; }
static size_t after(const std::string &s, size_t i)
{
    if (i >= s.size()) return s.size() + 1;
    if (i == 0 && s[0] == '/') { const size_t k = skip(s, 0); return k == s.size() ? k + 1 : k; }
    const size_t e = name_end(s, i);
    return e == s.size() ? e + 1 : skip(s, e);
}
static size_t before(const std::string &s, size_t i)
{
    if (i > s.size() && s.back() == '/' && skip(s, 0) != s.size()) return s.size();
    if (i > s.size()) i = s.size();
    while (i > 0 && s[i - 1] == '/') i--;
    while (i > 0 && s[i - 1] != '/') i--;
    return i == 0 || skip(s, 0) != s.size() ? i : 0;
}
static string_view part(const std::string &s, size_t i)
{
    if (i > s.size()) return string_view();
    if (i == 0 && !s.empty() && s[0] == '/') return "/";
    return string_view(s).substr(i, name_end(s, i) - i);
}
void path::iterator::_M_load() { _M_e._M_s = part(_M_p->_M_s, _M_b); }
path::iterator &path::iterator::operator++() { _M_b = after(_M_p->_M_s, _M_b); _M_load(); return *this; }
path::iterator &path::iterator::operator--()
{
    const std::string &s = _M_p->_M_s;
    size_t i = before(s, _M_b);
    if (i > 0 && i < s.size() && i == skip(s, 0) && i >= _M_b) i = 0;       /* from the first name to the root */
    _M_b = i;
    _M_load();
    return *this;
}
path::iterator path::begin() const { return iterator(this, first(_M_s)); }
path::iterator path::end() const { return iterator(this, _M_s.size() + 1); }

size_t path::_M_name() const noexcept { return _M_s.rfind('/') + 1; }
size_t path::_M_dot() const noexcept
{
    const size_t n = _M_name(), d = _M_s.rfind('.');
    return d == std::string::npos || d <= n || (d == n + 1 && _M_s[n] == '.' && d + 1 == _M_s.size()) ? _M_s.size() : d;
}
path path::relative_path() const { return path(_M_s.substr(skip(_M_s, 0))); }
path path::parent_path() const
{
    size_t n = _M_name();
    const size_t root = skip(_M_s, 0);
    if (n <= root) return path(_M_s.substr(0, root));       /* only the root is left */
    while (n > 0 && _M_s[n - 1] == '/') n--;
    return path(_M_s.substr(0, n));
}
path &path::operator/=(const path &p)
{
    if (p.is_absolute()) { if (this != &p) _M_s = p._M_s; return *this; }
    const std::string add = p._M_s;                         /* p may be this path */
    if (has_filename()) _M_s += '/';
    _M_s += add;
    return *this;
}
int path::compare(const path &p) const noexcept
{
    const std::string &a = _M_s, &b = p._M_s;
    if (is_absolute() != p.is_absolute()) return is_absolute() ? 1 : -1;
    size_t i = first(a), j = first(b);
    for (; i <= a.size() && j <= b.size(); i = after(a, i), j = after(b, j)) if (const int c = part(a, i).compare(part(b, j))) return c;
    return i <= a.size() ? 1 : j <= b.size() ? -1 : 0;
}
size_t hash_value(const path &p) noexcept
{
    const std::string &s = p.native();
    size_t h = 0;
    for (size_t i = first(s); i <= s.size(); i = after(s, i)) h = h * 31 + hash<string_view>()(part(s, i));
    return h;
}

path path::lexically_normal() const
{
    if (_M_s.empty()) return path();
    vector<string_view> v;
    const bool root = is_absolute();
    bool open = false;                                      /* the result ends with a / */
    for (size_t i = skip(_M_s, 0); i <= _M_s.size(); i = after(_M_s, i)) {
        const string_view n = part(_M_s, i);
        const bool slash = i + n.size() < _M_s.size();      /* a / follows */
        if (n.empty()) { open = !v.empty(); break; }
        if (n == ".") { open = !v.empty(); continue; }
        if (n == "..") {
            if (!v.empty() && v.back() != "..") { v.pop_back(); open = !v.empty(); continue; }
            if (root) continue;
        }
        v.push_back(n);
        open = slash;
    }
    path r;
    if (root) r._M_s = '/';
    for (size_t k = 0; k < v.size(); k++) { if (k) r._M_s += '/'; r._M_s += v[k]; }
    if (open && !v.empty() && v.back() != "..") r._M_s += '/';
    if (r._M_s.empty()) r._M_s = '.';
    return r;
}
path path::lexically_relative(const path &b) const
{
    if (is_absolute() != b.is_absolute()) return path();
    const std::string &s = _M_s, &t = b._M_s;
    size_t i = first(s), j = first(t);
    while (i <= s.size() && j <= t.size() && part(s, i) == part(t, j)) { i = after(s, i); j = after(t, j); }
    if (i > s.size() && j > t.size()) return path(".");
    long up = 0;
    for (; j <= t.size(); j = after(t, j)) { const string_view n = part(t, j); if (n == "..") up--; else if (!n.empty() && n != ".") up++; }
    if (up < 0) return path();
    if (up == 0 && (i > s.size() || part(s, i).empty())) return path(".");
    path r;
    while (up-- > 0) r /= "..";
    for (; i <= s.size(); i = after(s, i)) r /= path(std::string(part(s, i)));
    return r;
}

ostream &__path_put(ostream &o, const path &p) { return o << quoted(p.native()); }
istream &__path_get(istream &i, path &p) { std::string s; if (i >> quoted(s)) p = static_cast<std::string &&>(s); return i; }
wostream &__path_put(wostream &o, const path &p) { return o << quoted(p.wstring()); }
wistream &__path_get(wistream &i, path &p) { std::wstring s; if (i >> quoted(s)) p = s; return i; }

filesystem_error::~filesystem_error() {}
void filesystem_error::_M_set(const path &a, const path &b)
{
    std::string w = "filesystem error: ";
    w += system_error::what();
    if (!a.empty() || !b.empty()) w += " [" + a.native() + "]";
    if (!b.empty()) w += " [" + b.native() + "]";
    _M_p = make_shared<const _Paths>(_Paths{a, b, w});
}

}
}
