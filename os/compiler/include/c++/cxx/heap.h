/* cxx/heap.h -- a heap in an array: every element is not smaller than the two at 2i+1 and 2i+2 (part of <algorithm>) */
#ifndef _CXX_HEAP_H
#define _CXX_HEAP_H

#include <cxx/iter.h>
#include <cxx/move.h>

namespace std {

/* __v is to come in at __i or higher up */
template<class _It, class _Tp, class _Cmp> _CXX20C void __heap_up(_It __first, __iter_diff<_It> __i, _Tp &&__v, _Cmp &__c)
{
    while (__i > 0) {
        const __iter_diff<_It> __up = (__i - 1) / 2;
        if (!__c(*(__first + __up), __v)) break;
        *(__first + __i) = std::move(*(__first + __up));
        __i = __up;
    }
    *(__first + __i) = std::move(__v);
}
/* the place __i is empty: the bigger child goes up until there is none, then __v looks for its place from there */
template<class _It, class _Tp, class _Cmp> _CXX20C void __heap_down(_It __first, __iter_diff<_It> __i, __iter_diff<_It> __n, _Tp &&__v, _Cmp &__c)
{
    const __iter_diff<_It> __top = __i;
    for (;;) {
        __iter_diff<_It> __k = 2 * __i + 2;
        if (__k > __n) break;
        if (__k == __n || __c(*(__first + __k), *(__first + (__k - 1)))) --__k;
        *(__first + __i) = std::move(*(__first + __k));
        __i = __k;
    }
    while (__i > __top) {
        const __iter_diff<_It> __up = (__i - 1) / 2;
        if (!__c(*(__first + __up), __v)) break;
        *(__first + __i) = std::move(*(__first + __up));
        __i = __up;
    }
    *(__first + __i) = std::move(__v);
}
template<class _It, class _Cmp> _CXX20C void __push_heap(_It __first, _It __last, _Cmp &__c)
{
    if (__last - __first < 2) return;
    __iter_val<_It> __v(std::move(*(__last - 1)));
    std::__heap_up(__first, __last - __first - 1, std::move(__v), __c);
}
template<class _It, class _Cmp> _CXX20C void __pop_heap(_It __first, _It __last, _Cmp &__c)
{
    if (__last - __first < 2) return;
    --__last;
    __iter_val<_It> __v(std::move(*__last));
    *__last = std::move(*__first);
    std::__heap_down(__first, 0, __last - __first, std::move(__v), __c);
}
template<class _It, class _Cmp> _CXX20C void __make_heap(_It __first, _It __last, _Cmp &__c)
{
    const __iter_diff<_It> __n = __last - __first;
    for (__iter_diff<_It> __i = __n / 2; __i-- > 0; ) {
        __iter_val<_It> __v(std::move(*(__first + __i)));
        std::__heap_down(__first, __i, __n, std::move(__v), __c);
    }
}
template<class _It, class _Cmp> _CXX20C void __sort_heap(_It __first, _It __last, _Cmp &__c) { for (; __last - __first > 1; --__last) std::__pop_heap(__first, __last, __c); }

}

#endif
