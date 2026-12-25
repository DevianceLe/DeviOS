/* cxx/move.h -- move, forward, swap, addressof and their relatives (part of <utility>) */
#ifndef _CXX_MOVE_H
#define _CXX_MOVE_H

#include <type_traits>

namespace std {

template<class _Tp> constexpr remove_reference_t<_Tp> &&move(_Tp &&__t) noexcept { return static_cast<remove_reference_t<_Tp> &&>(__t); }
template<class _Tp> constexpr _Tp &&forward(remove_reference_t<_Tp> &__t) noexcept { return static_cast<_Tp &&>(__t); }
template<class _Tp> constexpr _Tp &&forward(remove_reference_t<_Tp> &&__t) noexcept
{
    static_assert(!is_lvalue_reference_v<_Tp>, "std::forward: an rvalue cannot become an lvalue");
    return static_cast<_Tp &&>(__t);
}
template<class _Tp> constexpr conditional_t<!is_nothrow_move_constructible_v<_Tp> && is_copy_constructible_v<_Tp>, const _Tp &, _Tp &&>
move_if_noexcept(_Tp &__t) noexcept { return static_cast<conditional_t<!is_nothrow_move_constructible_v<_Tp> && is_copy_constructible_v<_Tp>, const _Tp &, _Tp &&>>(__t); }

template<class _Tp> constexpr _Tp *addressof(_Tp &__t) noexcept { return __builtin_addressof(__t); }
template<class _Tp> const _Tp *addressof(const _Tp &&) = delete;

template<class _Tp> constexpr add_const_t<_Tp> &as_const(_Tp &__t) noexcept { return __t; }
template<class _Tp> void as_const(const _Tp &&) = delete;

template<class _Tp, class _Up = _Tp>
constexpr _Tp exchange(_Tp &__obj, _Up &&__new) noexcept(is_nothrow_move_constructible_v<_Tp> && is_nothrow_assignable_v<_Tp &, _Up>)
{
    _Tp __old = static_cast<_Tp &&>(__obj);
    __obj = static_cast<_Up &&>(__new);
    return __old;
}

/* ------------------------------------------------------------------ swap */
template<class _Tp, enable_if_t<is_move_constructible_v<_Tp> && is_move_assignable_v<_Tp>, int> = 0>
constexpr void swap(_Tp &__a, _Tp &__b) noexcept(is_nothrow_move_constructible_v<_Tp> && is_nothrow_move_assignable_v<_Tp>)
{
    _Tp __t = static_cast<_Tp &&>(__a);
    __a = static_cast<_Tp &&>(__b);
    __b = static_cast<_Tp &&>(__t);
}

template<class _Tp> struct is_swappable;
template<class _Tp> struct is_nothrow_swappable;
template<class _Tp, size_t __n, enable_if_t<is_swappable<_Tp>::value, int> = 0>
constexpr void swap(_Tp (&__a)[__n], _Tp (&__b)[__n]) noexcept(is_nothrow_swappable<_Tp>::value)
{
    for (size_t __i = 0; __i < __n; ++__i) swap(__a[__i], __b[__i]);
}

struct __swap_test {
    template<class _Tp, class _Up, class = decltype(swap(std::declval<_Tp>(), std::declval<_Up>())), class = decltype(swap(std::declval<_Up>(), std::declval<_Tp>()))>
    static bool_constant<noexcept(swap(std::declval<_Tp>(), std::declval<_Up>())) && noexcept(swap(std::declval<_Up>(), std::declval<_Tp>()))> __f(int);
    template<class, class> static void __f(...);
};
template<class _Tp, class _Up> using __swap_result = decltype(__swap_test::__f<_Tp, _Up>(0));
template<class _Tp, class _Up> inline constexpr bool is_swappable_with_v = !is_same_v<__swap_result<_Tp, _Up>, void>;
template<class _Tp, class _Up> inline constexpr bool is_nothrow_swappable_with_v = is_same_v<__swap_result<_Tp, _Up>, true_type>;
template<class _Tp, class _Up> struct is_swappable_with : bool_constant<is_swappable_with_v<_Tp, _Up>> {};
template<class _Tp, class _Up> struct is_nothrow_swappable_with : bool_constant<is_nothrow_swappable_with_v<_Tp, _Up>> {};
template<class _Tp> struct is_swappable : bool_constant<is_swappable_with_v<add_lvalue_reference_t<_Tp>, add_lvalue_reference_t<_Tp>>> {};
template<class _Tp> struct is_nothrow_swappable : bool_constant<is_nothrow_swappable_with_v<add_lvalue_reference_t<_Tp>, add_lvalue_reference_t<_Tp>>> {};
template<class _Tp> inline constexpr bool is_swappable_v = is_swappable<_Tp>::value;
template<class _Tp> inline constexpr bool is_nothrow_swappable_v = is_nothrow_swappable<_Tp>::value;

/* swap(a, b) found by the arguments' namespace or std::swap, from inside a class that has a swap of its own */
template<class _Tp> constexpr void __swap_adl(_Tp &__a, _Tp &__b) noexcept(is_nothrow_swappable_v<_Tp>) { swap(__a, __b); }

}

#endif
