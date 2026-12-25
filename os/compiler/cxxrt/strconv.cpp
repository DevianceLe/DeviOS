/* cxxrt/strconv.cpp -- stoi, stod ... and to_string of <string> */
#include <string>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>

namespace std {

/* calls strtol and its relatives with errno 0 before, and puts errno back after */
struct saved_errno {
    int old = errno;
    saved_errno() { errno = 0; }
    ~saved_errno() { if (errno == 0) errno = old; }
};
template<class R, class T, class C, class... Base> static R parse(T (*convert)(const C *, C **, Base...), const char *name, const basic_string<C> &s, size_t *used, Base... base)
{
    saved_errno e;
    C *end;
    const T v = convert(s.c_str(), &end, base...);
    if (end == s.c_str()) __throw_invalid_argument(name);
    if (errno == ERANGE || (sizeof(R) < sizeof(T) && static_cast<T>(static_cast<R>(v)) != v)) __throw_out_of_range(name);
    if (used) *used = size_t(end - s.c_str());
    return static_cast<R>(v);
}
int stoi(const string &s, size_t *n, int b) { return parse<int>(strtol, "stoi", s, n, b); }
long stol(const string &s, size_t *n, int b) { return parse<long>(strtol, "stol", s, n, b); }
unsigned long stoul(const string &s, size_t *n, int b) { return parse<unsigned long>(strtoul, "stoul", s, n, b); }
long long stoll(const string &s, size_t *n, int b) { return parse<long long>(strtoll, "stoll", s, n, b); }
unsigned long long stoull(const string &s, size_t *n, int b) { return parse<unsigned long long>(strtoull, "stoull", s, n, b); }
float stof(const string &s, size_t *n) { return parse<float>(strtof, "stof", s, n); }
double stod(const string &s, size_t *n) { return parse<double>(strtod, "stod", s, n); }
long double stold(const string &s, size_t *n) { return parse<long double>(strtold, "stold", s, n); }
int stoi(const wstring &s, size_t *n, int b) { return parse<int>(wcstol, "stoi", s, n, b); }
long stol(const wstring &s, size_t *n, int b) { return parse<long>(wcstol, "stol", s, n, b); }
unsigned long stoul(const wstring &s, size_t *n, int b) { return parse<unsigned long>(wcstoul, "stoul", s, n, b); }
long long stoll(const wstring &s, size_t *n, int b) { return parse<long long>(wcstoll, "stoll", s, n, b); }
unsigned long long stoull(const wstring &s, size_t *n, int b) { return parse<unsigned long long>(wcstoull, "stoull", s, n, b); }
float stof(const wstring &s, size_t *n) { return parse<float>(wcstof, "stof", s, n); }
double stod(const wstring &s, size_t *n) { return parse<double>(wcstod, "stod", s, n); }
long double stold(const wstring &s, size_t *n) { return parse<long double>(wcstold, "stold", s, n); }

template<class C> static basic_string<C> digits(unsigned long long v, bool minus)
{
    C b[24], *p = b + 24;
    do *--p = C('0' + v % 10); while (v /= 10);
    if (minus) *--p = C('-');
    return basic_string<C>(p, b + 24);
}
template<class C> static basic_string<C> digits(long long v) { return digits<C>(v < 0 ? 0 - static_cast<unsigned long long>(v) : static_cast<unsigned long long>(v), v < 0); }
template<class C, class T> static basic_string<C> fixed(const char *format, T v)
{
    char b[48];                                              /* enough for most; the biggest numbers have thousands of digits */
    const int n = snprintf(b, sizeof b, format, v);
    if (n < int(sizeof b)) return basic_string<C>(b, b + n);
    string s(size_t(n), '\0');
    snprintf(&s[0], size_t(n) + 1, format, v);
    return basic_string<C>(s.begin(), s.end());
}
string to_string(int v) { return digits<char>(static_cast<long long>(v)); }
string to_string(unsigned v) { return digits<char>(v, false); }
string to_string(long v) { return digits<char>(static_cast<long long>(v)); }
string to_string(unsigned long v) { return digits<char>(v, false); }
string to_string(long long v) { return digits<char>(v); }
string to_string(unsigned long long v) { return digits<char>(v, false); }
string to_string(float v) { return fixed<char>("%f", static_cast<double>(v)); }
string to_string(double v) { return fixed<char>("%f", v); }
string to_string(long double v) { return fixed<char>("%Lf", v); }
wstring to_wstring(int v) { return digits<wchar_t>(static_cast<long long>(v)); }
wstring to_wstring(unsigned v) { return digits<wchar_t>(v, false); }
wstring to_wstring(long v) { return digits<wchar_t>(static_cast<long long>(v)); }
wstring to_wstring(unsigned long v) { return digits<wchar_t>(v, false); }
wstring to_wstring(long long v) { return digits<wchar_t>(v); }
wstring to_wstring(unsigned long long v) { return digits<wchar_t>(v, false); }
wstring to_wstring(float v) { return fixed<wchar_t>("%f", static_cast<double>(v)); }
wstring to_wstring(double v) { return fixed<wchar_t>("%f", v); }
wstring to_wstring(long double v) { return fixed<wchar_t>("%Lf", v); }

}
