/* cxx/adaptor.h -- what stack, queue and priority_queue have in common */
#ifndef _CXX_ADAPTOR_H
#define _CXX_ADAPTOR_H

#include <cxx/alloc.h>
#include <cxx/cmp3.h>

#define _CXX_ADAPTOR_TYPES(_Seq) \
protected: \
    _Seq c; \
public: \
    using container_type = _Seq; \
    using value_type = typename _Seq::value_type; \
    using size_type = typename _Seq::size_type; \
    using reference = typename _Seq::reference; \
    using const_reference = typename _Seq::const_reference;
#ifdef _CXX_SPACESHIP
#define _CXX_ADAPTOR_OPS(__name, _Tp, _Seq) \
    friend bool operator==(const __name &__a, const __name &__b) { return __a.c == __b.c; } \
    friend bool operator!=(const __name &__a, const __name &__b) { return __a.c != __b.c; } \
    friend bool operator<(const __name &__a, const __name &__b) { return __a.c < __b.c; } \
    friend bool operator>(const __name &__a, const __name &__b) { return __a.c > __b.c; } \
    friend bool operator<=(const __name &__a, const __name &__b) { return __a.c <= __b.c; } \
    friend bool operator>=(const __name &__a, const __name &__b) { return __a.c >= __b.c; } \
    template<class _Sq = _Seq> friend auto operator<=>(const __name &__a, const __name &__b) -> decltype(static_cast<const _Sq &>(__a.c) <=> static_cast<const _Sq &>(__b.c)) { return static_cast<const _Sq &>(__a.c) <=> static_cast<const _Sq &>(__b.c); }
#else
#define _CXX_ADAPTOR_OPS(__name, _Tp, _Seq) \
    friend bool operator==(const __name &__a, const __name &__b) { return __a.c == __b.c; } \
    friend bool operator!=(const __name &__a, const __name &__b) { return __a.c != __b.c; } \
    friend bool operator<(const __name &__a, const __name &__b) { return __a.c < __b.c; } \
    friend bool operator>(const __name &__a, const __name &__b) { return __a.c > __b.c; } \
    friend bool operator<=(const __name &__a, const __name &__b) { return __a.c <= __b.c; } \
    friend bool operator>=(const __name &__a, const __name &__b) { return __a.c >= __b.c; }
#endif

#endif
