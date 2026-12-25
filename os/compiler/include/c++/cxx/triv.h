/* cxx/triv.h -- copying and moving for optional and variant: trivial where it is trivial for all the values, missing where it is missing.
 *
 * __triv_all<_Base, _Ts...> is _Base with the right four functions.  _Base has __make_from(o) and __set_from(o), which
 * copy or move the value of another one. */
#ifndef _CXX_TRIV_H
#define _CXX_TRIV_H

#include <cxx/move.h>

namespace std {

/* 2: trivial, 1: possible, 0: not there */
template<class... _Ts> inline constexpr int __cc_kind = (is_trivially_copy_constructible_v<_Ts> && ...) ? 2 : (is_copy_constructible_v<_Ts> && ...) ? 1 : 0;
template<class... _Ts> inline constexpr int __mc_kind = (is_trivially_move_constructible_v<_Ts> && ...) ? 2 : (is_move_constructible_v<_Ts> && ...) ? 1 : 0;
template<class... _Ts> inline constexpr int __ca_kind = ((is_trivially_copy_constructible_v<_Ts> && is_trivially_copy_assignable_v<_Ts> && is_trivially_destructible_v<_Ts>) && ...) ? 2 : ((is_copy_constructible_v<_Ts> && is_copy_assignable_v<_Ts>) && ...) ? 1 : 0;
template<class... _Ts> inline constexpr int __ma_kind = ((is_trivially_move_constructible_v<_Ts> && is_trivially_move_assignable_v<_Ts> && is_trivially_destructible_v<_Ts>) && ...) ? 2 : ((is_move_constructible_v<_Ts> && is_move_assignable_v<_Ts>) && ...) ? 1 : 0;

/* one class for each of the four; the others stay as the class below has them */
#define _CXX_TRIV(__name, __cc, __mc, __ca, __ma) \
template<class _Bp, bool _Nx> struct __name : _Bp { \
    using _Bp::_Bp; \
    constexpr __name() = default; \
    __cc \
    __mc \
    __ca \
    __ma \
};
#define _CXX_CC(__name) _CXX20C __name(const __name &__o) : _Bp() { this->__make_from(static_cast<const _Bp &>(__o)); }
#define _CXX_MC(__name) _CXX20C __name(__name &&__o) noexcept(_Nx) : _Bp() { this->__make_from(static_cast<_Bp &&>(__o)); }
#define _CXX_CA(__name) _CXX20C __name &operator=(const __name &__o) { this->__set_from(static_cast<const _Bp &>(__o)); return *this; }
#define _CXX_MA(__name) _CXX20C __name &operator=(__name &&__o) noexcept(_Nx) { this->__set_from(static_cast<_Bp &&>(__o)); return *this; }
_CXX_TRIV(__triv_cc, _CXX_CC(__triv_cc), __triv_cc(__triv_cc &&) = default;, __triv_cc &operator=(const __triv_cc &) = default;, __triv_cc &operator=(__triv_cc &&) = default;)
_CXX_TRIV(__triv_mc, __triv_mc(const __triv_mc &) = default;, _CXX_MC(__triv_mc), __triv_mc &operator=(const __triv_mc &) = default;, __triv_mc &operator=(__triv_mc &&) = default;)
_CXX_TRIV(__triv_ca, __triv_ca(const __triv_ca &) = default;, __triv_ca(__triv_ca &&) = default;, _CXX_CA(__triv_ca), __triv_ca &operator=(__triv_ca &&) = default;)
_CXX_TRIV(__triv_ma, __triv_ma(const __triv_ma &) = default;, __triv_ma(__triv_ma &&) = default;, __triv_ma &operator=(const __triv_ma &) = default;, _CXX_MA(__triv_ma))
_CXX_TRIV(__triv_no_cc, __triv_no_cc(const __triv_no_cc &) = delete;, __triv_no_cc(__triv_no_cc &&) = default;, __triv_no_cc &operator=(const __triv_no_cc &) = default;, __triv_no_cc &operator=(__triv_no_cc &&) = default;)
_CXX_TRIV(__triv_no_ca, __triv_no_ca(const __triv_no_ca &) = default;, __triv_no_ca(__triv_no_ca &&) = default;, __triv_no_ca &operator=(const __triv_no_ca &) = delete;, __triv_no_ca &operator=(__triv_no_ca &&) = default;)
_CXX_TRIV(__triv_no_a, __triv_no_a(const __triv_no_a &) = default;, __triv_no_a(__triv_no_a &&) = default;, __triv_no_a &operator=(const __triv_no_a &) = delete;, )
#undef _CXX_TRIV
#undef _CXX_CC
#undef _CXX_MC
#undef _CXX_CA
#undef _CXX_MA
/* the usual case: all four are there and none is trivial */
template<class _Bp, bool _Nc, bool _Na> struct __triv_none : _Bp {
    using _Bp::_Bp;
    constexpr __triv_none() = default;
    _CXX20C __triv_none(const __triv_none &__o) : _Bp() { this->__make_from(static_cast<const _Bp &>(__o)); }
    _CXX20C __triv_none(__triv_none &&__o) noexcept(_Nc) : _Bp() { this->__make_from(static_cast<_Bp &&>(__o)); }
    _CXX20C __triv_none &operator=(const __triv_none &__o) { this->__set_from(static_cast<const _Bp &>(__o)); return *this; }
    _CXX20C __triv_none &operator=(__triv_none &&__o) noexcept(_Na) { this->__set_from(static_cast<_Bp &&>(__o)); return *this; }
};

template<int _Cc, int _Mc, int _Ca, int _Ma, bool _Nc, bool _Na> struct __triv_pick {
    template<class _Bp> using __with_mc = conditional_t<_Mc == 1, __triv_mc<_Bp, _Nc>, _Bp>;
    template<class _Bp> using __with_cc = conditional_t<_Cc == 1, __triv_cc<_Bp, false>, conditional_t<_Cc == 0, __triv_no_cc<_Bp, false>, _Bp>>;
    template<class _Bp> using __with_ma = conditional_t<_Ma == 1, __triv_ma<_Bp, _Na>, _Bp>;
    template<class _Bp> using __with_ca = conditional_t<_Ca == 1, __triv_ca<_Bp, false>, conditional_t<_Ca == 0, conditional_t<_Ma == 0, __triv_no_a<_Bp, false>, __triv_no_ca<_Bp, false>>, _Bp>>;
    template<class _Bp> using __type = __with_ca<__with_ma<__with_cc<__with_mc<_Bp>>>>;
};
template<bool _Nc, bool _Na> struct __triv_pick<2, 2, 2, 2, _Nc, _Na> { template<class _Bp> using __type = _Bp; };
template<bool _Nc, bool _Na> struct __triv_pick<1, 1, 1, 1, _Nc, _Na> { template<class _Bp> using __type = __triv_none<_Bp, _Nc, _Na>; };
template<class _Base, class... _Ts> using __triv_all = typename __triv_pick<__cc_kind<_Ts...>, __mc_kind<_Ts...>, __ca_kind<_Ts...>, __ma_kind<_Ts...>,
    (is_nothrow_move_constructible_v<_Ts> && ...), ((is_nothrow_move_constructible_v<_Ts> && is_nothrow_move_assignable_v<_Ts>) && ...)>::template __type<_Base>;

}

#endif
