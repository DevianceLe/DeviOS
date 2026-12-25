/* cxx/algobase.h -- the small algorithms that containers need: min, max, copy, move, fill, equal ...
 * (part of <algorithm>).  Ranges of plain values in arrays go through memmove, memset and memcmp. */
#ifndef _CXX_ALGOBASE_H
#define _CXX_ALGOBASE_H

#include <cxx/func.h>
#include <cxx/iter.h>
#include <cxx/minmax.h>
#include <cxx/pair.h>

namespace std {

struct __less { template<class _Ta, class _Tb> constexpr bool operator()(const _Ta &__a, const _Tb &__b) const { return __a < __b; } };
struct __equal { template<class _Ta, class _Tb> constexpr bool operator()(const _Ta &__a, const _Tb &__b) const { return __a == __b; } };

/* arrays of the same plain type: their bytes can be copied */
template<class _In, class _Out> inline constexpr bool __bytes_ok = false;
template<class _Tp> inline constexpr bool __bytes_ok<_Tp *, _Tp *> = __is_trivially_copyable(_Tp) && !is_volatile_v<_Tp>;
template<class _Tp> inline constexpr bool __bytes_ok<const _Tp *, _Tp *> = __is_trivially_copyable(_Tp) && !is_volatile_v<_Tp>;
/* and compared, when equal values have equal bytes */
template<class _Ia, class _Ib> inline constexpr bool __bytes_cmp = false;
template<class _Tp, class _Up> inline constexpr bool __bytes_cmp<_Tp *, _Up *> = is_same_v<remove_const_t<_Tp>, remove_const_t<_Up>> && (is_integral_v<_Tp> || is_pointer_v<_Tp>) && !is_volatile_v<_Tp> && !is_volatile_v<_Up>;

/* ------------------------------------------------------------------ swap */
template<class _Ia, class _Ib> _CXX20C void iter_swap(_Ia __a, _Ib __b) { swap(*__a, *__b); }
template<class _Ia, class _Ib> _CXX20C _Ib swap_ranges(_Ia __first, _Ia __last, _Ib __to)
{
    for (; __first != __last; ++__first, (void)++__to) swap(*__first, *__to);
    return __to;
}

/* ------------------------------------------------------------------ copy and move */
template<class _In, class _Out> _CXX20C _Out __copy(_In __first, _In __last, _Out __to)
{
    if constexpr (__bytes_ok<_In, _Out>) {
        if (!__builtin_is_constant_evaluated()) {
            const size_t __n = __last - __first;
            if (__n) __builtin_memmove(static_cast<void *>(__to), __first, __n * sizeof(*__first));
            return __to + __n;
        }
    }
    for (; __first != __last; ++__first, (void)++__to) *__to = *__first;
    return __to;
}
template<class _In, class _Out> _CXX20C _Out __copy_back(_In __first, _In __last, _Out __end)
{
    if constexpr (__bytes_ok<_In, _Out>) {
        if (!__builtin_is_constant_evaluated()) {
            const size_t __n = __last - __first;
            if (__n) __builtin_memmove(static_cast<void *>(__end - __n), __first, __n * sizeof(*__first));
            return __end - __n;
        }
    }
    while (__first != __last) *--__end = *--__last;
    return __end;
}
template<class _In, class _Out> _CXX20C _Out __move(_In __first, _In __last, _Out __to)
{
    if constexpr (__bytes_ok<_In, _Out>) return std::__copy(__first, __last, __to);
    else {
        for (; __first != __last; ++__first, (void)++__to) *__to = std::move(*__first);
        return __to;
    }
}
template<class _In, class _Out> _CXX20C _Out __move_back(_In __first, _In __last, _Out __end)
{
    if constexpr (__bytes_ok<_In, _Out>) return std::__copy_back(__first, __last, __end);
    else {
        while (__first != __last) *--__end = std::move(*--__last);
        return __end;
    }
}
template<class _In, class _Out> _CXX20C _Out copy(_In __first, _In __last, _Out __to) { return std::__rebase(__to, std::__copy(std::__base(__first), std::__base(__last), std::__base(__to))); }
template<class _In, class _Out> _CXX20C _Out copy_backward(_In __first, _In __last, _Out __end) { return std::__rebase(__end, std::__copy_back(std::__base(__first), std::__base(__last), std::__base(__end))); }
template<class _In, class _Out> _CXX20C _Out move(_In __first, _In __last, _Out __to) { return std::__rebase(__to, std::__move(std::__base(__first), std::__base(__last), std::__base(__to))); }
template<class _In, class _Out> _CXX20C _Out move_backward(_In __first, _In __last, _Out __end) { return std::__rebase(__end, std::__move_back(std::__base(__first), std::__base(__last), std::__base(__end))); }
template<class _In, class _Size, class _Out> _CXX20C _Out copy_n(_In __first, _Size __n, _Out __to)
{
    if (__n <= 0) return __to;
    if constexpr (__iter_is<_In, random_access_iterator_tag>) return std::copy(__first, __first + __n, __to);
    else {
        for (;;) {
            *__to = *__first;
            ++__to;
            if (--__n == 0) return __to;
            ++__first;
        }
    }
}

/* ------------------------------------------------------------------ fill */
template<class _It, class _Tp> _CXX20C void __fill(_It __first, _It __last, const _Tp &__v)
{
    if constexpr (is_pointer_v<_It> && !is_volatile_v<remove_pointer_t<_It>> && sizeof(*__first) == 1 && is_integral_v<_Tp> && is_integral_v<__iter_val<_It>> && !is_same_v<__iter_val<_It>, bool>) {
        if (!__builtin_is_constant_evaluated()) {
            if (__first != __last) __builtin_memset(static_cast<void *>(__first), static_cast<int>(static_cast<unsigned char>(__v)), __last - __first);
            return;
        }
    }
    if constexpr (is_arithmetic_v<_Tp>) { const _Tp __t = __v; for (; __first != __last; ++__first) *__first = __t; }
    else for (; __first != __last; ++__first) *__first = __v;
}
template<class _It, class _Tp> _CXX20C void fill(_It __first, _It __last, const _Tp &__v) { std::__fill(std::__base(__first), std::__base(__last), __v); }
template<class _It, class _Size, class _Tp> _CXX20C _It fill_n(_It __first, _Size __n, const _Tp &__v)
{
    if constexpr (__iter_is<_It, random_access_iterator_tag>) { if (__n <= 0) return __first; _It __last = __first + __n; std::fill(__first, __last, __v); return __last; }
    else { for (; __n > 0; --__n, (void)++__first) *__first = __v; return __first; }
}

/* ------------------------------------------------------------------ compare two ranges */
template<class _Ia, class _Ib> _CXX20C bool __equal_to(_Ia __a, _Ia __end, _Ib __b)
{
    if constexpr (__bytes_cmp<_Ia, _Ib>) {
        if (!__builtin_is_constant_evaluated()) return __a == __end || !__builtin_memcmp(__a, __b, (__end - __a) * sizeof(*__a));
    }
    for (; __a != __end; ++__a, (void)++__b) if (!(*__a == *__b)) return false;
    return true;
}
template<class _Ia, class _Ib> _CXX20C bool equal(_Ia __a, _Ia __enda, _Ib __b) { return std::__equal_to(std::__base(__a), std::__base(__enda), std::__base(__b)); }
template<class _Ia, class _Ib, class _Pr> _CXX20C bool equal(_Ia __a, _Ia __enda, _Ib __b, _Pr __p)
{
    for (; __a != __enda; ++__a, (void)++__b) if (!__p(*__a, *__b)) return false;
    return true;
}
template<class _Ia, class _Ib, class _Pr> _CXX20C bool __equal4(_Ia __a, _Ia __enda, _Ib __b, _Ib __endb, _Pr __p)
{
    if constexpr (__iter_is<_Ia, random_access_iterator_tag> && __iter_is<_Ib, random_access_iterator_tag>) { if (__enda - __a != __endb - __b) return false; }
    for (; __a != __enda && __b != __endb; ++__a, (void)++__b) if (!__p(*__a, *__b)) return false;
    return __a == __enda && __b == __endb;
}
template<class _Ia, class _Ib> _CXX20C bool equal(_Ia __a, _Ia __enda, _Ib __b, _Ib __endb) { return std::__equal4(__a, __enda, __b, __endb, __equal()); }
template<class _Ia, class _Ib, class _Pr> _CXX20C bool equal(_Ia __a, _Ia __enda, _Ib __b, _Ib __endb, _Pr __p) { return std::__equal4<_Ia, _Ib, _Pr &>(__a, __enda, __b, __endb, __p); }

template<class _Ia, class _Ib, class _Cmp> _CXX20C bool __lex_less(_Ia __a, _Ia __enda, _Ib __b, _Ib __endb, _Cmp __c)
{
    for (; __a != __enda && __b != __endb; ++__a, (void)++__b) {
        if (__c(*__a, *__b)) return true;
        if (__c(*__b, *__a)) return false;
    }
    return __a == __enda && __b != __endb;
}
template<class _Ia, class _Ib> _CXX20C bool lexicographical_compare(_Ia __a, _Ia __enda, _Ib __b, _Ib __endb) { return std::__lex_less(__a, __enda, __b, __endb, __less()); }
template<class _Ia, class _Ib, class _Cmp> _CXX20C bool lexicographical_compare(_Ia __a, _Ia __enda, _Ib __b, _Ib __endb, _Cmp __c) { return std::__lex_less<_Ia, _Ib, _Cmp &>(__a, __enda, __b, __endb, __c); }
#ifdef _CXX_SPACESHIP
template<class _Ia, class _Ib, class _Cmp> constexpr auto lexicographical_compare_three_way(_Ia __a, _Ia __enda, _Ib __b, _Ib __endb, _Cmp __c) -> decltype(__c(*__a, *__b))
{
    for (; __a != __enda && __b != __endb; ++__a, (void)++__b) if (auto __r = __c(*__a, *__b); __r != 0) return __r;
    return __a != __enda ? strong_ordering::greater : __b != __endb ? strong_ordering::less : strong_ordering::equal;
}
template<class _Ia, class _Ib> constexpr auto lexicographical_compare_three_way(_Ia __a, _Ia __enda, _Ib __b, _Ib __endb) { return std::lexicographical_compare_three_way(__a, __enda, __b, __endb, compare_three_way()); }
#endif

template<class _Ia, class _Ib> _CXX20C pair<_Ia, _Ib> mismatch(_Ia __a, _Ia __enda, _Ib __b) { while (__a != __enda && *__a == *__b) { ++__a; ++__b; } return pair<_Ia, _Ib>(__a, __b); }
template<class _Ia, class _Ib, class _Pr> _CXX20C pair<_Ia, _Ib> mismatch(_Ia __a, _Ia __enda, _Ib __b, _Pr __p) { while (__a != __enda && __p(*__a, *__b)) { ++__a; ++__b; } return pair<_Ia, _Ib>(__a, __b); }
template<class _Ia, class _Ib> _CXX20C pair<_Ia, _Ib> mismatch(_Ia __a, _Ia __enda, _Ib __b, _Ib __endb) { while (__a != __enda && __b != __endb && *__a == *__b) { ++__a; ++__b; } return pair<_Ia, _Ib>(__a, __b); }
template<class _Ia, class _Ib, class _Pr> _CXX20C pair<_Ia, _Ib> mismatch(_Ia __a, _Ia __enda, _Ib __b, _Ib __endb, _Pr __p) { while (__a != __enda && __b != __endb && __p(*__a, *__b)) { ++__a; ++__b; } return pair<_Ia, _Ib>(__a, __b); }

}

#endif
