/* cxx/minmax.h -- min and max of two values (part of <algorithm>; many programs take them from <cmath>) */
#ifndef _CXX_MINMAX_H
#define _CXX_MINMAX_H

#include <cxx/config.h>

namespace std {

template<class _Tp> constexpr const _Tp &min(const _Tp &__a, const _Tp &__b) { return __b < __a ? __b : __a; }
template<class _Tp> constexpr const _Tp &max(const _Tp &__a, const _Tp &__b) { return __a < __b ? __b : __a; }
template<class _Tp, class _Cmp> constexpr const _Tp &min(const _Tp &__a, const _Tp &__b, _Cmp __c) { return __c(__b, __a) ? __b : __a; }
template<class _Tp, class _Cmp> constexpr const _Tp &max(const _Tp &__a, const _Tp &__b, _Cmp __c) { return __c(__a, __b) ? __b : __a; }

}

#endif
