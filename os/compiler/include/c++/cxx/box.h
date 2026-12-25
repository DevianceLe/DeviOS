/* cxx/box.h -- a member that takes no room when its type is empty: a deleter, an allocator (a base class; _Nr tells several apart) */
#ifndef _CXX_BOX_H
#define _CXX_BOX_H

#include <type_traits>

namespace std {

template<class _Tp, int _Nr = 0, bool = is_empty_v<_Tp> && !is_final_v<_Tp>> struct __box {
    _Tp _M_v;
    constexpr __box() : _M_v() {}
    template<class _Up> constexpr explicit __box(_Up &&__u) : _M_v(static_cast<_Up &&>(__u)) {}
    constexpr _Tp &__get() noexcept { return _M_v; }
    constexpr const _Tp &__get() const noexcept { return _M_v; }
};
template<class _Tp, int _Nr> struct __box<_Tp, _Nr, true> : _Tp {
    constexpr __box() : _Tp() {}
    template<class _Up> constexpr explicit __box(_Up &&__u) : _Tp(static_cast<_Up &&>(__u)) {}
    constexpr _Tp &__get() noexcept { return *this; }
    constexpr const _Tp &__get() const noexcept { return *this; }
};

}

#endif
