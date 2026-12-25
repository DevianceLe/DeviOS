/* cxx/hash.h -- hash<T> for plain types (part of <functional>; strings, pointers ... add their own) */
#ifndef _CXX_HASH_H
#define _CXX_HASH_H

#include <type_traits>

namespace std {

size_t __hash_bytes(const void *, size_t) noexcept;          /* in the runtime */
constexpr size_t __hash_more(size_t __h, size_t __v) noexcept { return __h ^ (__v + 0x9E3779B97F4A7C15ul + (__h << 6) + (__h >> 2)); }

/* strings: to compare a few is quicker than to compute this */
template<class _Hash> inline constexpr bool __slow_hash = false;

template<class _Tp> struct __hash_value {
#ifndef _CXX20
    using argument_type = _Tp;
    using result_type = size_t;
#endif
    size_t operator()(_Tp __v) const noexcept { return static_cast<size_t>(__v); }
};
template<class _Tp> struct __hash_float {
#ifndef _CXX20
    using argument_type = _Tp;
    using result_type = size_t;
#endif
    size_t operator()(_Tp __v) const noexcept { return __v != 0 ? std::__hash_bytes(&__v, sizeof(_Tp) == 16 ? 10 : sizeof(_Tp)) : 0; }   /* 0 and -0 are equal */
};
/* enums have a hash; types without one cannot be used as a hash<T> */
template<class _Tp, bool = is_enum_v<_Tp>> struct __hash_other : __hash_value<_Tp> {};
template<class _Tp> struct __hash_other<_Tp, false> {
    __hash_other() = delete;
    __hash_other(const __hash_other &) = delete;
    __hash_other &operator=(const __hash_other &) = delete;
    ~__hash_other() = delete;
};
template<class _Tp> struct hash : __hash_other<_Tp> {};
template<class _Tp> struct hash<_Tp *> {
#ifndef _CXX20
    using argument_type = _Tp *;
    using result_type = size_t;
#endif
    size_t operator()(_Tp *__p) const noexcept { return reinterpret_cast<size_t>(__p); }
};
template<> struct hash<nullptr_t> { size_t operator()(nullptr_t) const noexcept { return 0; } };
template<> struct hash<bool> : __hash_value<bool> {};
template<> struct hash<char> : __hash_value<char> {};
template<> struct hash<signed char> : __hash_value<signed char> {};
template<> struct hash<unsigned char> : __hash_value<unsigned char> {};
template<> struct hash<wchar_t> : __hash_value<wchar_t> {};
template<> struct hash<char16_t> : __hash_value<char16_t> {};
template<> struct hash<char32_t> : __hash_value<char32_t> {};
#ifdef __cpp_char8_t
template<> struct hash<char8_t> : __hash_value<char8_t> {};
#endif
template<> struct hash<short> : __hash_value<short> {};
template<> struct hash<unsigned short> : __hash_value<unsigned short> {};
template<> struct hash<int> : __hash_value<int> {};
template<> struct hash<unsigned int> : __hash_value<unsigned int> {};
template<> struct hash<long> : __hash_value<long> {};
template<> struct hash<unsigned long> : __hash_value<unsigned long> {};
template<> struct hash<long long> : __hash_value<long long> {};
template<> struct hash<unsigned long long> : __hash_value<unsigned long long> {};
template<> struct hash<float> : __hash_float<float> {};
template<> struct hash<double> : __hash_float<double> {};
template<> struct hash<long double> : __hash_float<long double> {};
#ifndef __STRICT_ANSI__
template<> struct hash<__int128> : __hash_value<__int128> {};
template<> struct hash<unsigned __int128> : __hash_value<unsigned __int128> {};
#endif

}

#endif
