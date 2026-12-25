/* cxx/traits.h -- char_traits: what a string knows about its characters (part of <string>) */
#ifndef _CXX_TRAITS_H
#define _CXX_TRAITS_H

#include <type_traits>
#include <cxx/cmp3.h>

namespace std {

typedef long streamoff;
typedef ptrdiff_t streamsize;
template<class _St> class fpos {                              /* a place in a stream */
    streamoff _M_off;
    _St _M_st;
public:
    constexpr fpos(streamoff __o = 0) : _M_off(__o), _M_st() {}
    constexpr operator streamoff() const { return _M_off; }
    constexpr _St state() const { return _M_st; }
    constexpr void state(_St __s) { _M_st = __s; }
    constexpr fpos &operator+=(streamoff __o) { _M_off += __o; return *this; }
    constexpr fpos &operator-=(streamoff __o) { _M_off -= __o; return *this; }
    /* templates, so that no built-in operator fits as well */
    template<class _Int, enable_if_t<is_integral_v<_Int>, int> = 0> constexpr fpos operator+(_Int __o) const { fpos __t(*this); __t._M_off += __o; return __t; }
    template<class _Int, enable_if_t<is_integral_v<_Int>, int> = 0> constexpr fpos operator-(_Int __o) const { fpos __t(*this); __t._M_off -= __o; return __t; }
};
template<class _St> constexpr streamoff operator-(const fpos<_St> &__a, const fpos<_St> &__b) { return streamoff(__a) - streamoff(__b); }
template<class _St> constexpr bool operator==(const fpos<_St> &__a, const fpos<_St> &__b) { return streamoff(__a) == streamoff(__b); }
template<class _St> constexpr bool operator!=(const fpos<_St> &__a, const fpos<_St> &__b) { return streamoff(__a) != streamoff(__b); }
struct __mbstate { unsigned __a, __b; };
typedef fpos<__mbstate> streampos;
typedef streampos wstreampos;

template<class _Ch, class _Int> struct __char_traits {
    using char_type = _Ch;
    using int_type = _Int;
    using off_type = streamoff;
    using pos_type = streampos;
    using state_type = __mbstate;
#ifdef _CXX20
    using comparison_category = strong_ordering;
#endif
    static constexpr void assign(_Ch &__a, const _Ch &__b) noexcept { __a = __b; }
    static constexpr bool eq(_Ch __a, _Ch __b) noexcept { return __a == __b; }
    static constexpr bool lt(_Ch __a, _Ch __b) noexcept { return __a < __b; }
    static constexpr int compare(const _Ch *__a, const _Ch *__b, size_t __n)
    {
        for (; __n; --__n, ++__a, ++__b) { if (*__a < *__b) return -1; if (*__b < *__a) return 1; }
        return 0;
    }
    static constexpr size_t length(const _Ch *__s) { size_t __n = 0; while (__s[__n] != _Ch()) ++__n; return __n; }
    static constexpr const _Ch *find(const _Ch *__s, size_t __n, const _Ch &__c) { for (; __n; --__n, ++__s) if (*__s == __c) return __s; return nullptr; }
    static _CXX20C _Ch *move(_Ch *__d, const _Ch *__s, size_t __n)
    {
        if (__builtin_is_constant_evaluated()) {
            bool __up = false;                               /* does __d lie inside __s? */
            for (size_t __k = 0; __k < __n; ++__k) if (__s + __k == __d) __up = true;
            if (__up) while (__n) { --__n; __d[__n] = __s[__n]; } else for (size_t __k = 0; __k < __n; ++__k) __d[__k] = __s[__k];
        } else if (__n) __builtin_memmove(__d, __s, __n * sizeof(_Ch));
        return __d;
    }
    static _CXX20C _Ch *copy(_Ch *__d, const _Ch *__s, size_t __n)
    {
        if (__builtin_is_constant_evaluated()) for (size_t __k = 0; __k < __n; ++__k) __d[__k] = __s[__k];
        else if (__n) __builtin_memcpy(__d, __s, __n * sizeof(_Ch));
        return __d;
    }
    static _CXX20C _Ch *assign(_Ch *__d, size_t __n, _Ch __c) { for (size_t __k = 0; __k < __n; ++__k) __d[__k] = __c; return __d; }
    static constexpr int_type not_eof(int_type __c) noexcept { return __c == eof() ? int_type(0) : __c; }
    static constexpr _Ch to_char_type(int_type __c) noexcept { return static_cast<_Ch>(__c); }
    static constexpr int_type to_int_type(_Ch __c) noexcept { return static_cast<int_type>(__c); }
    static constexpr bool eq_int_type(int_type __a, int_type __b) noexcept { return __a == __b; }
    static constexpr int_type eof() noexcept { return static_cast<int_type>(-1); }
};
template<class _Ch> struct char_traits : __char_traits<_Ch, unsigned long> {};
template<> struct char_traits<char> : __char_traits<char, int> {
    static constexpr bool lt(char __a, char __b) noexcept { return static_cast<unsigned char>(__a) < static_cast<unsigned char>(__b); }
    static constexpr int compare(const char *__a, const char *__b, size_t __n)
    {
        if (__builtin_is_constant_evaluated()) { for (; __n; --__n, ++__a, ++__b) if (*__a != *__b) return lt(*__a, *__b) ? -1 : 1; return 0; }
        return __n ? __builtin_memcmp(__a, __b, __n) : 0;
    }
    static constexpr size_t length(const char *__s)
    {
        if (__builtin_is_constant_evaluated()) { size_t __n = 0; while (__s[__n]) ++__n; return __n; }
        return __builtin_strlen(__s);
    }
    static constexpr const char *find(const char *__s, size_t __n, const char &__c)
    {
        if (__builtin_is_constant_evaluated()) { for (; __n; --__n, ++__s) if (*__s == __c) return __s; return nullptr; }
        return __n ? static_cast<const char *>(__builtin_memchr(__s, __c, __n)) : nullptr;
    }
    static _CXX20C char *assign(char *__d, size_t __n, char __c)
    {
        if (__builtin_is_constant_evaluated()) for (size_t __k = 0; __k < __n; ++__k) __d[__k] = __c;
        else if (__n) __builtin_memset(__d, __c, __n);
        return __d;
    }
    static constexpr void assign(char &__a, const char &__b) noexcept { __a = __b; }
    static constexpr int to_int_type(char __c) noexcept { return static_cast<int>(static_cast<unsigned char>(__c)); }
};
template<> struct char_traits<wchar_t> : __char_traits<wchar_t, unsigned int> {};
template<> struct char_traits<char16_t> : __char_traits<char16_t, unsigned short> {
    static constexpr unsigned short to_int_type(char16_t __c) noexcept { return __c == 0xFFFF ? 0xFFFD : static_cast<unsigned short>(__c); }
};
template<> struct char_traits<char32_t> : __char_traits<char32_t, unsigned int> {};
#ifdef __cpp_char8_t
template<> struct char_traits<char8_t> : __char_traits<char8_t, unsigned int> {};
#endif

}

#endif
