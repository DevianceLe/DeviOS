/* cxx/sort.h -- sorting (part of <algorithm>) */
#ifndef _CXX_SORT_H
#define _CXX_SORT_H

#include <cxx/algobase.h>
#include <cxx/heap.h>
#include <new>

namespace std {

/* __v moves down from __i until the element before it is not bigger; such an element has to be there */
template<class _It, class _Tp, class _Cmp> _CXX20C void __sink_in(_It __i, _Tp &&__v, _Cmp &__c)
{
    _It __p = __i;
    for (--__p; __c(__v, *__p); --__p) { *__i = std::move(*__p); __i = __p; }
    *__i = std::move(__v);
}
template<class _It, class _Cmp> _CXX20C void __insert_sort(_It __first, _It __last, _Cmp &__c)
{
    if (__first == __last) return;
    for (_It __i = std::next(__first); __i != __last; ++__i) {
        __iter_val<_It> __v(std::move(*__i));
        if (__c(__v, *__first)) { std::__move_back(__first, __i, std::next(__i)); *__first = std::move(__v); }
        else std::__sink_in(__i, std::move(__v), __c);
    }
}
/* the middle one of three goes to __to */
template<class _It, class _Cmp> _CXX20C void __middle_to(_It __to, _It __x, _It __y, _It __z, _Cmp &__c)
{
    if (__c(*__x, *__y)) std::iter_swap(__to, __c(*__y, *__z) ? __y : __c(*__x, *__z) ? __z : __x);
    else std::iter_swap(__to, __c(*__x, *__z) ? __x : __c(*__y, *__z) ? __z : __y);
}
/* splits: no element before the result is bigger than one behind it */
template<class _It, class _Cmp> _CXX20C _It __split(_It __first, _It __last, _Cmp &__c)
{
    std::__middle_to(__first, __first + 1, __first + (__last - __first) / 2, __last - 1, __c);
    _It __lo = __first + 1, __hi = __last;
    for (;; ++__lo) {
        while (__c(*__lo, *__first)) ++__lo;
        do --__hi; while (__c(*__first, *__hi));
        if (!(__lo < __hi)) return __lo;
        std::iter_swap(__lo, __hi);
    }
}
/* the smallest __mid - __first elements to the front, in order */
template<class _It, class _Cmp> _CXX20C void __partial_sort(_It __first, _It __mid, _It __last, _Cmp &__c)
{
    if (__first == __mid) return;
    std::__make_heap(__first, __mid, __c);
    for (_It __i = __mid; __i != __last; ++__i) if (__c(*__i, *__first)) {
        __iter_val<_It> __v(std::move(*__i));
        *__i = std::move(*__first);
        std::__heap_down(__first, __iter_diff<_It>(0), __mid - __first, std::move(__v), __c);
    }
    std::__sort_heap(__first, __mid, __c);
}
template<class _Dist> constexpr int __sort_depth(_Dist __n) { int __d = 0; for (; __n > 1; __n /= 2) __d += 2; return __d; }
/* quicksort (D. Musser: Introspective sorting and selection algorithms, 1997); parts of up to 16 stay unsorted in themselves */
template<class _It, class _Cmp> _CXX20C void __quick_sort(_It __first, _It __last, int __depth, _Cmp &__c)
{
    while (__last - __first > 16) {
        if (__depth-- == 0) { std::__partial_sort(__first, __last, __last, __c); return; }
        _It __cut = std::__split(__first, __last, __c);
        std::__quick_sort(__cut, __last, __depth, __c);
        __last = __cut;
    }
}
template<class _It, class _Cmp> _CXX20C void __sort(_It __first, _It __last, _Cmp &__c)
{
    if (__last - __first < 2) return;
    std::__quick_sort(__first, __last, std::__sort_depth(__last - __first), __c);
    if (__last - __first <= 16) std::__insert_sort(__first, __last, __c);
    else {
        std::__insert_sort(__first, __first + 16, __c);
        for (_It __i = __first + 16; __i != __last; ++__i) { __iter_val<_It> __v(std::move(*__i)); std::__sink_in(__i, std::move(__v), __c); }
    }
}
template<class _It, class _Cmp> _CXX20C void __nth_element(_It __first, _It __nth, _It __last, _Cmp &__c)
{
    if (__first == __last || __nth == __last) return;
    int __depth = std::__sort_depth(__last - __first);
    while (__last - __first > 3) {
        if (__depth-- == 0) { std::__partial_sort(__first, __nth + 1, __last, __c); return; }
        _It __cut = std::__split(__first, __last, __c);
        if (__cut <= __nth) __first = __cut; else __last = __cut;
    }
    std::__insert_sort(__first, __last, __c);
}

/* ------------------------------------------------------------------ merging */
template<class _Ia, class _Ib, class _Out, class _Cmp> _CXX20C _Out __merge(_Ia __a, _Ia __enda, _Ib __b, _Ib __endb, _Out __to, _Cmp &__c)
{
    for (; __a != __enda && __b != __endb; ++__to) {
        if (__c(*__b, *__a)) { *__to = *__b; ++__b; }
        else { *__to = *__a; ++__a; }
    }
    return std::__copy(__b, __endb, std::__copy(__a, __enda, __to));
}
/* room for some elements, as many as there is memory for */
template<class _Tp> class __temp_room {
    _Tp *_M_p, *_M_end;
    ptrdiff_t _M_n;
public:
    explicit __temp_room(ptrdiff_t __n) : _M_p(nullptr), _M_n(0)
    {
        for (; __n > 0 && __n <= ptrdiff_t(size_t(-1) / 2 / sizeof(_Tp)); __n /= 2) {
            if constexpr (alignof(_Tp) > 16) _M_p = static_cast<_Tp *>(::operator new(__n * sizeof(_Tp), align_val_t(alignof(_Tp)), nothrow));
            else _M_p = static_cast<_Tp *>(::operator new(__n * sizeof(_Tp), nothrow));
            if (_M_p) { _M_n = __n; break; }
        }
        _M_end = _M_p;
    }
    ~__temp_room()
    {
        __clear();
        if constexpr (alignof(_Tp) > 16) ::operator delete(_M_p, align_val_t(alignof(_Tp)));
        else ::operator delete(_M_p);
    }
    __temp_room(const __temp_room &) = delete;
    ptrdiff_t __size() const { return _M_n; }
    _Tp *begin() const { return _M_p; }
    _Tp *end() const { return _M_end; }
    template<class _It> void __take(_It __first, _It __last) { __clear(); for (; __first != __last; ++__first, (void)++_M_end) ::new (static_cast<void *>(_M_end)) _Tp(std::move(*__first)); }
    template<class _Up> void __add(_Up &&__v) { ::new (static_cast<void *>(_M_end)) _Tp(static_cast<_Up &&>(__v)); ++_M_end; }
    void __clear() { if constexpr (is_trivially_destructible_v<_Tp>) _M_end = _M_p; else while (_M_end != _M_p) (--_M_end)->~_Tp(); }
};
template<class _It, class _Tp, class _Cmp> _CXX20C _It __lower(_It __first, _It __last, const _Tp &__v, _Cmp &__c)
{
    __iter_diff<_It> __n = std::distance(__first, __last);
    while (__n > 0) {
        const __iter_diff<_It> __half = __n / 2;
        _It __m = std::next(__first, __half);
        if (__c(*__m, __v)) { __first = ++__m; __n -= __half + 1; }
        else __n = __half;
    }
    return __first;
}
template<class _It, class _Tp, class _Cmp> _CXX20C _It __upper(_It __first, _It __last, const _Tp &__v, _Cmp &__c)
{
    __iter_diff<_It> __n = std::distance(__first, __last);
    while (__n > 0) {
        const __iter_diff<_It> __half = __n / 2;
        _It __m = std::next(__first, __half);
        if (!__c(__v, *__m)) { __first = ++__m; __n -= __half + 1; }
        else __n = __half;
    }
    return __first;
}
template<class _It> _CXX20C void __reverse(_It __first, _It __last)
{
    if constexpr (__iter_is<_It, random_access_iterator_tag>) { if (__first != __last) for (--__last; __first < __last; ++__first, (void)--__last) std::iter_swap(__first, __last); }
    else while (__first != __last && __first != --__last) { std::iter_swap(__first, __last); ++__first; }
}
template<class _It> _CXX20C _It __rotate(_It __first, _It __mid, _It __last)
{
    if (__first == __mid) return __last;
    if (__mid == __last) return __first;
    if constexpr (__iter_is<_It, random_access_iterator_tag>) {
        const __iter_diff<_It> __n = __last - __first, __k = __mid - __first;
        if (__k == __n - __k) { std::swap_ranges(__first, __mid, __mid); return __mid; }
        if constexpr (is_trivially_copyable_v<__iter_val<_It>>) {
            if (__k == 1) { __iter_val<_It> __v = std::move(*__first); *std::__move(__mid, __last, __first) = std::move(__v); return __last - 1; }
            if (__n - __k == 1) { __iter_val<_It> __v = std::move(*__mid); std::__move_back(__first, __mid, __last); *__first = std::move(__v); return __first + 1; }
        }
        std::__reverse(__first, __mid);
        std::__reverse(__mid, __last);
        std::__reverse(__first, __last);
        return __first + (__n - __k);
    } else {
        /* what is behind the middle changes places with the front; what is left over then is the same task again */
        _It __result = __last;
        for (;;) {
            _It __w = __first, __next = __first;            /* __next: where the first element is now */
            for (_It __r = __mid; __r != __last; ++__w, (void)++__r) { if (__w == __next) __next = __r; std::iter_swap(__w, __r); }
            if (__result == __last) __result = __w;
            if (__w == __next) break;
            __first = __w;
            __mid = __next;
        }
        return __result;
    }
}
/* two sorted parts, __na and __nb long, become one; __room may be too small for them */
template<class _It, class _Room, class _Cmp> void __merge_in(_It __first, _It __mid, _It __last, __iter_diff<_It> __na, __iter_diff<_It> __nb, _Room &__room, _Cmp &__c)
{
    while (__na && __nb) {
        if (__na <= __nb && __na <= __room.__size()) {
            __room.__take(__first, __mid);
            auto *__a = __room.begin(), *__enda = __room.end();
            for (; __a != __enda; ++__first) {
                if (__mid == __last) { std::__move(__a, __enda, __first); return; }
                if (__c(*__mid, *__a)) { *__first = std::move(*__mid); ++__mid; }
                else { *__first = std::move(*__a); ++__a; }
            }
            return;
        }
        if (__nb <= __room.__size()) {
            __room.__take(__mid, __last);
            auto *__b = __room.begin(), *__endb = __room.end();
            while (__b != __endb) {
                if (__mid == __first) { std::__move_back(__b, __endb, __last); return; }
                _It __p = __mid;
                if (__c(*(__endb - 1), *--__p)) { *--__last = std::move(*__p); __mid = __p; }
                else *--__last = std::move(*--__endb);
            }
            return;
        }
        if (__na + __nb == 2) { if (__c(*__mid, *__first)) std::iter_swap(__first, __mid); return; }
        _It __x = __first, __y = __mid;
        __iter_diff<_It> __nx, __ny;
        if (__na > __nb) { __nx = __na / 2; std::advance(__x, __nx); __y = std::__lower(__mid, __last, *__x, __c); __ny = std::distance(__mid, __y); }
        else { __ny = __nb / 2; std::advance(__y, __ny); __x = std::__upper(__first, __mid, *__y, __c); __nx = std::distance(__first, __x); }
        _It __new = std::__rotate(__x, __mid, __y);
        std::__merge_in(__first, __x, __new, __nx, __ny, __room, __c);
        __first = __new;
        __mid = __y;
        __na -= __nx;
        __nb -= __ny;
    }
}
template<class _It, class _Room, class _Cmp> void __stable_sort(_It __first, _It __last, __iter_diff<_It> __n, _Room &__room, _Cmp &__c)
{
    if (__n <= 12) { std::__insert_sort(__first, __last, __c); return; }
    _It __mid = __first + __n / 2;
    std::__stable_sort(__first, __mid, __n / 2, __room, __c);
    std::__stable_sort(__mid, __last, __n - __n / 2, __room, __c);
    if (__c(*__mid, *(__mid - 1))) std::__merge_in(__first, __mid, __last, __n / 2, __n - __n / 2, __room, __c);
}

}

#endif
