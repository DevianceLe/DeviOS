/* cxx/pair.h -- std::pair, index sequences and the names structured bindings use (part of <utility>) */
#ifndef _CXX_PAIR_H
#define _CXX_PAIR_H

#include <cxx/move.h>
#include <cxx/cmp3.h>

namespace std {

/* ------------------------------------------------------------------ 0, 1, 2 ... */
template<class _Tp, _Tp... _Is> struct integer_sequence {
    using value_type = _Tp;
    static constexpr size_t size() noexcept { return sizeof...(_Is); }
};
template<size_t... _Is> using index_sequence = integer_sequence<size_t, _Is...>;
/* two halves, the second one moved up */
template<class _Sa, class _Sb> struct __seq_join;
template<size_t... _Is, size_t... _Js> struct __seq_join<index_sequence<_Is...>, index_sequence<_Js...>> { using type = index_sequence<_Is..., (sizeof...(_Is) + _Js)...>; };
template<size_t _Np> struct __seq_of : __seq_join<typename __seq_of<_Np / 2>::type, typename __seq_of<_Np - _Np / 2>::type> {};
template<> struct __seq_of<0> { using type = index_sequence<>; };
template<> struct __seq_of<1> { using type = index_sequence<0>; };
template<class _Tp, class _Seq> struct __seq_cast;
template<class _Tp, size_t... _Is> struct __seq_cast<_Tp, index_sequence<_Is...>> { using type = integer_sequence<_Tp, static_cast<_Tp>(_Is)...>; };
template<size_t _Np> using make_index_sequence = typename __seq_of<_Np>::type;
template<class _Tp, _Tp _Np> using make_integer_sequence = typename __seq_cast<_Tp, typename __seq_of<static_cast<size_t>(_Np)>::type>::type;
template<class... _Tp> using index_sequence_for = make_index_sequence<sizeof...(_Tp)>;

template<size_t, class...> struct __nth_type {};                 /* the type with this number in a list */
template<class _Tp, class... _Rest> struct __nth_type<0, _Tp, _Rest...> { using type = _Tp; };
template<size_t _Ip, class _Tp, class... _Rest> struct __nth_type<_Ip, _Tp, _Rest...> : __nth_type<_Ip - 1, _Rest...> {};

/* ------------------------------------------------------------------ tuple-like types */
template<class> struct tuple_size;
template<class _Tp> using __has_tuple_size = integral_constant<size_t, tuple_size<_Tp>::value>;
template<class, class _Tp> struct __tuple_size_cv {};
template<class _Tp> struct __tuple_size_cv<void_t<__has_tuple_size<_Tp>>, _Tp> : integral_constant<size_t, tuple_size<_Tp>::value> {};
template<class _Tp> struct tuple_size<const _Tp> : __tuple_size_cv<void, _Tp> {};
template<class _Tp> struct tuple_size<volatile _Tp> : __tuple_size_cv<void, _Tp> {};
template<class _Tp> struct tuple_size<const volatile _Tp> : __tuple_size_cv<void, _Tp> {};
template<class _Tp> inline constexpr size_t tuple_size_v = tuple_size<_Tp>::value;
template<size_t, class> struct tuple_element;
template<size_t _Ip, class _Tp> struct tuple_element<_Ip, const _Tp> { using type = const typename tuple_element<_Ip, _Tp>::type; };
template<size_t _Ip, class _Tp> struct tuple_element<_Ip, volatile _Tp> { using type = volatile typename tuple_element<_Ip, _Tp>::type; };
template<size_t _Ip, class _Tp> struct tuple_element<_Ip, const volatile _Tp> { using type = const volatile typename tuple_element<_Ip, _Tp>::type; };
template<size_t _Ip, class _Tp> using tuple_element_t = typename tuple_element<_Ip, _Tp>::type;

struct piecewise_construct_t { explicit piecewise_construct_t() = default; };
inline constexpr piecewise_construct_t piecewise_construct{};
template<class...> class tuple;
struct __nothing_like_it;                      /* a parameter of this type fits no argument */

/* ------------------------------------------------------------------ pair */
#ifdef _CXX23
/* types with get<0> and get<1> that a pair or a tuple can be made of: array, tuple (and pair for a tuple) say so themselves */
template<class> inline constexpr bool __tuple_like_v = false;
template<class... _Ts> inline constexpr bool __tuple_like_v<tuple<_Ts...>> = true;
template<class _Tp, size_t _Np> concept __tuple_like = __tuple_like_v<remove_cvref_t<_Tp>> && tuple_size<remove_cvref_t<_Tp>>::value == _Np;
template<class _Tp> concept __pair_like = __tuple_like<_Tp, 2>;
#endif
template<class _T1, class _T2> struct pair {
    using first_type = _T1;
    using second_type = _T2;
    _T1 first;
    _T2 second;

    template<class _U1 = _T1, class _U2 = _T2, enable_if_t<is_default_constructible_v<_U1> && is_default_constructible_v<_U2>, int> = 0>
    constexpr pair() : first(), second() {}
    pair(const pair &) = default;
    pair(pair &&) = default;
    template<class _U1 = _T1, class _U2 = _T2, enable_if_t<is_copy_constructible_v<_U1> && is_copy_constructible_v<_U2>, int> = 0>
    explicit(!is_convertible_v<const _T1 &, _T1> || !is_convertible_v<const _T2 &, _T2>) constexpr pair(const _T1 &__a, const _T2 &__b) : first(__a), second(__b) {}
    template<class _U1 = _T1, class _U2 = _T2, enable_if_t<is_constructible_v<_T1, _U1> && is_constructible_v<_T2, _U2>, int> = 0>
    explicit(!is_convertible_v<_U1, _T1> || !is_convertible_v<_U2, _T2>) constexpr pair(_U1 &&__a, _U2 &&__b) : first(static_cast<_U1 &&>(__a)), second(static_cast<_U2 &&>(__b)) {}
    template<class _U1, class _U2, enable_if_t<is_constructible_v<_T1, const _U1 &> && is_constructible_v<_T2, const _U2 &>, int> = 0>
    explicit(!is_convertible_v<const _U1 &, _T1> || !is_convertible_v<const _U2 &, _T2>) constexpr pair(const pair<_U1, _U2> &__p) : first(__p.first), second(__p.second) {}
    template<class _U1, class _U2, enable_if_t<is_constructible_v<_T1, _U1> && is_constructible_v<_T2, _U2>, int> = 0>
    explicit(!is_convertible_v<_U1, _T1> || !is_convertible_v<_U2, _T2>) constexpr pair(pair<_U1, _U2> &&__p) : first(static_cast<_U1 &&>(__p.first)), second(static_cast<_U2 &&>(__p.second)) {}
    template<class... _As, class... _Bs>
    _CXX20C pair(piecewise_construct_t, tuple<_As...> __a, tuple<_Bs...> __b) : pair(__a, __b, index_sequence_for<_As...>(), index_sequence_for<_Bs...>()) {}

    constexpr pair &operator=(conditional_t<is_copy_assignable_v<_T1> && is_copy_assignable_v<_T2>, const pair &, const __nothing_like_it &> __p) { first = __p.first; second = __p.second; return *this; }
    constexpr pair &operator=(conditional_t<is_move_assignable_v<_T1> && is_move_assignable_v<_T2>, pair &&, __nothing_like_it &&> __p) noexcept(is_nothrow_move_assignable_v<_T1> && is_nothrow_move_assignable_v<_T2>)
    { first = static_cast<_T1 &&>(__p.first); second = static_cast<_T2 &&>(__p.second); return *this; }
    template<class _U1, class _U2, enable_if_t<is_assignable_v<_T1 &, const _U1 &> && is_assignable_v<_T2 &, const _U2 &>, int> = 0>
    constexpr pair &operator=(const pair<_U1, _U2> &__p) { first = __p.first; second = __p.second; return *this; }
    template<class _U1, class _U2, enable_if_t<is_assignable_v<_T1 &, _U1> && is_assignable_v<_T2 &, _U2>, int> = 0>
    constexpr pair &operator=(pair<_U1, _U2> &&__p) { first = static_cast<_U1 &&>(__p.first); second = static_cast<_U2 &&>(__p.second); return *this; }

#ifdef _CXX23
    /* C++23: from everything that is like a pair, and assignment through pairs of references that are constants themselves */
    template<class _U1, class _U2> requires is_constructible_v<_T1, _U1 &> && is_constructible_v<_T2, _U2 &>
    explicit(!is_convertible_v<_U1 &, _T1> || !is_convertible_v<_U2 &, _T2>) constexpr pair(pair<_U1, _U2> &__p) : first(__p.first), second(__p.second) {}
    template<class _U1, class _U2> requires is_constructible_v<_T1, const _U1> && is_constructible_v<_T2, const _U2>
    explicit(!is_convertible_v<const _U1, _T1> || !is_convertible_v<const _U2, _T2>) constexpr pair(const pair<_U1, _U2> &&__p) : first(static_cast<const _U1 &&>(__p.first)), second(static_cast<const _U2 &&>(__p.second)) {}
    template<__pair_like _Pr> requires is_constructible_v<_T1, decltype(get<0>(std::declval<_Pr>()))> && is_constructible_v<_T2, decltype(get<1>(std::declval<_Pr>()))>
    explicit(!is_convertible_v<decltype(get<0>(std::declval<_Pr>())), _T1> || !is_convertible_v<decltype(get<1>(std::declval<_Pr>())), _T2>) constexpr pair(_Pr &&__p) : first(get<0>(static_cast<_Pr &&>(__p))), second(get<1>(static_cast<_Pr &&>(__p))) {}
    constexpr const pair &operator=(const pair &__p) const requires is_copy_assignable_v<const _T1> && is_copy_assignable_v<const _T2> { first = __p.first; second = __p.second; return *this; }
    constexpr const pair &operator=(pair &&__p) const requires is_assignable_v<const _T1 &, _T1> && is_assignable_v<const _T2 &, _T2> { first = static_cast<_T1 &&>(__p.first); second = static_cast<_T2 &&>(__p.second); return *this; }
    template<class _U1, class _U2> requires is_assignable_v<const _T1 &, const _U1 &> && is_assignable_v<const _T2 &, const _U2 &>
    constexpr const pair &operator=(const pair<_U1, _U2> &__p) const { first = __p.first; second = __p.second; return *this; }
    template<class _U1, class _U2> requires is_assignable_v<const _T1 &, _U1> && is_assignable_v<const _T2 &, _U2>
    constexpr const pair &operator=(pair<_U1, _U2> &&__p) const { first = static_cast<_U1 &&>(__p.first); second = static_cast<_U2 &&>(__p.second); return *this; }
    template<__pair_like _Pr> requires is_assignable_v<_T1 &, decltype(get<0>(std::declval<_Pr>()))> && is_assignable_v<_T2 &, decltype(get<1>(std::declval<_Pr>()))>
    constexpr pair &operator=(_Pr &&__p) { first = get<0>(static_cast<_Pr &&>(__p)); second = get<1>(static_cast<_Pr &&>(__p)); return *this; }
    template<__pair_like _Pr> requires is_assignable_v<const _T1 &, decltype(get<0>(std::declval<_Pr>()))> && is_assignable_v<const _T2 &, decltype(get<1>(std::declval<_Pr>()))>
    constexpr const pair &operator=(_Pr &&__p) const { first = get<0>(static_cast<_Pr &&>(__p)); second = get<1>(static_cast<_Pr &&>(__p)); return *this; }
    constexpr void swap(const pair &__p) const requires is_swappable_v<const _T1> && is_swappable_v<const _T2> { std::__swap_adl(first, __p.first); std::__swap_adl(second, __p.second); }
#endif
    constexpr void swap(pair &__p) noexcept(is_nothrow_swappable_v<_T1> && is_nothrow_swappable_v<_T2>) { std::__swap_adl(first, __p.first); std::__swap_adl(second, __p.second); }
private:
    template<class _Ta, class _Tb, size_t... _Is, size_t... _Js>
    constexpr pair(_Ta &__a, _Tb &__b, index_sequence<_Is...>, index_sequence<_Js...>);      /* in <tuple> */
};
template<class _T1, class _T2> pair(_T1, _T2) -> pair<_T1, _T2>;

template<class _T1, class _T2, enable_if_t<is_swappable_v<_T1> && is_swappable_v<_T2>, int> = 0>
constexpr void swap(pair<_T1, _T2> &__a, pair<_T1, _T2> &__b) noexcept(noexcept(__a.swap(__b))) { __a.swap(__b); }
#ifdef _CXX23
template<class _T1, class _T2> requires is_swappable_v<const _T1> && is_swappable_v<const _T2> constexpr void swap(const pair<_T1, _T2> &__a, const pair<_T1, _T2> &__b) { __a.swap(__b); }
template<class _T1, class _T2, class _U1, class _U2> requires requires { typename pair<common_type_t<_T1, _U1>, common_type_t<_T2, _U2>>; }
struct common_type<pair<_T1, _T2>, pair<_U1, _U2>> { using type = pair<common_type_t<_T1, _U1>, common_type_t<_T2, _U2>>; };
template<class _T1, class _T2, class _U1, class _U2, template<class> class _Qt, template<class> class _Qu> requires requires { typename pair<common_reference_t<_Qt<_T1>, _Qu<_U1>>, common_reference_t<_Qt<_T2>, _Qu<_U2>>>; }
struct basic_common_reference<pair<_T1, _T2>, pair<_U1, _U2>, _Qt, _Qu> { using type = pair<common_reference_t<_Qt<_T1>, _Qu<_U1>>, common_reference_t<_Qt<_T2>, _Qu<_U2>>>; };
#endif
template<class _T1, class _T2>
constexpr pair<__unwrap_decay_t<_T1>, __unwrap_decay_t<_T2>> make_pair(_T1 &&__a, _T2 &&__b)
{ return pair<__unwrap_decay_t<_T1>, __unwrap_decay_t<_T2>>(static_cast<_T1 &&>(__a), static_cast<_T2 &&>(__b)); }

#ifdef _CXX_SPACESHIP
template<class _T1, class _T2, class _U1, class _U2>
constexpr auto operator==(const pair<_T1, _T2> &__a, const pair<_U1, _U2> &__b) -> decltype(bool(__a.first == __b.first), bool(__a.second == __b.second)) { return __a.first == __b.first && __a.second == __b.second; }
template<class _T1, class _T2, class _U1, class _U2>
constexpr common_comparison_category_t<__synth3_t<_T1, _U1>, __synth3_t<_T2, _U2>> operator<=>(const pair<_T1, _T2> &__a, const pair<_U1, _U2> &__b)
{
    if (auto __c = std::__synth3way(__a.first, __b.first); __c != 0) return __c;
    return std::__synth3way(__a.second, __b.second);
}
#else
template<class _T1, class _T2> constexpr bool operator==(const pair<_T1, _T2> &__a, const pair<_T1, _T2> &__b) { return __a.first == __b.first && __a.second == __b.second; }
template<class _T1, class _T2> constexpr bool operator<(const pair<_T1, _T2> &__a, const pair<_T1, _T2> &__b) { return __a.first < __b.first || (!(__b.first < __a.first) && __a.second < __b.second); }
template<class _T1, class _T2> constexpr bool operator!=(const pair<_T1, _T2> &__a, const pair<_T1, _T2> &__b) { return !(__a == __b); }
template<class _T1, class _T2> constexpr bool operator>(const pair<_T1, _T2> &__a, const pair<_T1, _T2> &__b) { return __b < __a; }
template<class _T1, class _T2> constexpr bool operator<=(const pair<_T1, _T2> &__a, const pair<_T1, _T2> &__b) { return !(__b < __a); }
template<class _T1, class _T2> constexpr bool operator>=(const pair<_T1, _T2> &__a, const pair<_T1, _T2> &__b) { return !(__a < __b); }
#endif

template<class _T1, class _T2> struct tuple_size<pair<_T1, _T2>> : integral_constant<size_t, 2> {};
template<class _T1, class _T2> struct tuple_element<0, pair<_T1, _T2>> { using type = _T1; };
template<class _T1, class _T2> struct tuple_element<1, pair<_T1, _T2>> { using type = _T2; };
template<size_t _Ip, class _T1, class _T2> constexpr tuple_element_t<_Ip, pair<_T1, _T2>> &get(pair<_T1, _T2> &__p) noexcept
{ if constexpr (_Ip == 0) return __p.first; else return __p.second; }
template<size_t _Ip, class _T1, class _T2> constexpr const tuple_element_t<_Ip, pair<_T1, _T2>> &get(const pair<_T1, _T2> &__p) noexcept
{ if constexpr (_Ip == 0) return __p.first; else return __p.second; }
template<size_t _Ip, class _T1, class _T2> constexpr tuple_element_t<_Ip, pair<_T1, _T2>> &&get(pair<_T1, _T2> &&__p) noexcept
{ if constexpr (_Ip == 0) return static_cast<_T1 &&>(__p.first); else return static_cast<_T2 &&>(__p.second); }
template<size_t _Ip, class _T1, class _T2> constexpr const tuple_element_t<_Ip, pair<_T1, _T2>> &&get(const pair<_T1, _T2> &&__p) noexcept
{ if constexpr (_Ip == 0) return static_cast<const _T1 &&>(__p.first); else return static_cast<const _T2 &&>(__p.second); }
template<class _Tp, class _Up> constexpr _Tp &get(pair<_Tp, _Up> &__p) noexcept { return __p.first; }
template<class _Tp, class _Up> constexpr const _Tp &get(const pair<_Tp, _Up> &__p) noexcept { return __p.first; }
template<class _Tp, class _Up> constexpr _Tp &&get(pair<_Tp, _Up> &&__p) noexcept { return static_cast<_Tp &&>(__p.first); }
template<class _Tp, class _Up> constexpr _Tp &get(pair<_Up, _Tp> &__p) noexcept { return __p.second; }
template<class _Tp, class _Up> constexpr const _Tp &get(const pair<_Up, _Tp> &__p) noexcept { return __p.second; }
template<class _Tp, class _Up> constexpr _Tp &&get(pair<_Up, _Tp> &&__p) noexcept { return static_cast<_Tp &&>(__p.second); }

}

#endif
