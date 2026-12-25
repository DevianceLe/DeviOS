/* cxx/cmp3.h -- the results of <=> (<compare> without its concepts)
 * One signed char: -1 less, 0 equal, 1 greater, 2 unordered.  The compiler makes these for built-in types. */
#ifndef _CXX_CMP3_H
#define _CXX_CMP3_H

#include <type_traits>

#ifdef _CXX20
namespace std {

struct __zero_only { constexpr __zero_only(__zero_only *) noexcept {} };        /* what the 0 in (a <=> b) < 0 turns into */

class partial_ordering {
    signed char _M_v;
    friend class weak_ordering;
    friend class strong_ordering;
    constexpr explicit partial_ordering(signed char __v) noexcept : _M_v(__v) {}
public:
    static const partial_ordering less, equivalent, greater, unordered;
    friend constexpr bool operator==(partial_ordering __v, __zero_only) noexcept { return __v._M_v == 0; }
    friend constexpr bool operator<(partial_ordering __v, __zero_only) noexcept { return __v._M_v == -1; }
    friend constexpr bool operator>(partial_ordering __v, __zero_only) noexcept { return __v._M_v == 1; }
    friend constexpr bool operator<=(partial_ordering __v, __zero_only) noexcept { return __v._M_v <= 0; }
    friend constexpr bool operator>=(partial_ordering __v, __zero_only) noexcept { return __v._M_v == 0 || __v._M_v == 1; }
    friend constexpr bool operator<(__zero_only, partial_ordering __v) noexcept { return __v._M_v == 1; }
    friend constexpr bool operator>(__zero_only, partial_ordering __v) noexcept { return __v._M_v == -1; }
    friend constexpr bool operator<=(__zero_only, partial_ordering __v) noexcept { return __v._M_v == 0 || __v._M_v == 1; }
    friend constexpr bool operator>=(__zero_only, partial_ordering __v) noexcept { return __v._M_v <= 0; }
#ifdef _CXX_SPACESHIP
    friend constexpr bool operator==(partial_ordering, partial_ordering) noexcept = default;
    friend constexpr partial_ordering operator<=>(partial_ordering __v, __zero_only) noexcept { return __v; }
    friend constexpr partial_ordering operator<=>(__zero_only, partial_ordering __v) noexcept { return partial_ordering(__v._M_v == 2 ? 2 : -__v._M_v); }
#else
    friend constexpr bool operator==(partial_ordering __a, partial_ordering __b) noexcept { return __a._M_v == __b._M_v; }
    friend constexpr bool operator!=(partial_ordering __a, partial_ordering __b) noexcept { return __a._M_v != __b._M_v; }
    friend constexpr bool operator!=(partial_ordering __v, __zero_only) noexcept { return __v._M_v != 0; }
#endif
};
inline constexpr partial_ordering partial_ordering::less(-1);
inline constexpr partial_ordering partial_ordering::equivalent(0);
inline constexpr partial_ordering partial_ordering::greater(1);
inline constexpr partial_ordering partial_ordering::unordered(2);

class weak_ordering {
    signed char _M_v;
    friend class strong_ordering;
    constexpr explicit weak_ordering(signed char __v) noexcept : _M_v(__v) {}
public:
    static const weak_ordering less, equivalent, greater;
    constexpr operator partial_ordering() const noexcept { return partial_ordering(_M_v); }
    friend constexpr bool operator==(weak_ordering __v, __zero_only) noexcept { return __v._M_v == 0; }
    friend constexpr bool operator<(weak_ordering __v, __zero_only) noexcept { return __v._M_v < 0; }
    friend constexpr bool operator>(weak_ordering __v, __zero_only) noexcept { return __v._M_v > 0; }
    friend constexpr bool operator<=(weak_ordering __v, __zero_only) noexcept { return __v._M_v <= 0; }
    friend constexpr bool operator>=(weak_ordering __v, __zero_only) noexcept { return __v._M_v >= 0; }
    friend constexpr bool operator<(__zero_only, weak_ordering __v) noexcept { return __v._M_v > 0; }
    friend constexpr bool operator>(__zero_only, weak_ordering __v) noexcept { return __v._M_v < 0; }
    friend constexpr bool operator<=(__zero_only, weak_ordering __v) noexcept { return __v._M_v >= 0; }
    friend constexpr bool operator>=(__zero_only, weak_ordering __v) noexcept { return __v._M_v <= 0; }
#ifdef _CXX_SPACESHIP
    friend constexpr bool operator==(weak_ordering, weak_ordering) noexcept = default;
    friend constexpr weak_ordering operator<=>(weak_ordering __v, __zero_only) noexcept { return __v; }
    friend constexpr weak_ordering operator<=>(__zero_only, weak_ordering __v) noexcept { return weak_ordering(-__v._M_v); }
#else
    friend constexpr bool operator==(weak_ordering __a, weak_ordering __b) noexcept { return __a._M_v == __b._M_v; }
    friend constexpr bool operator!=(weak_ordering __a, weak_ordering __b) noexcept { return __a._M_v != __b._M_v; }
    friend constexpr bool operator!=(weak_ordering __v, __zero_only) noexcept { return __v._M_v != 0; }
#endif
};
inline constexpr weak_ordering weak_ordering::less(-1);
inline constexpr weak_ordering weak_ordering::equivalent(0);
inline constexpr weak_ordering weak_ordering::greater(1);

class strong_ordering {
    signed char _M_v;
    constexpr explicit strong_ordering(signed char __v) noexcept : _M_v(__v) {}
public:
    static const strong_ordering less, equal, equivalent, greater;
    constexpr operator partial_ordering() const noexcept { return partial_ordering(_M_v); }
    constexpr operator weak_ordering() const noexcept { return weak_ordering(_M_v); }
    friend constexpr bool operator==(strong_ordering __v, __zero_only) noexcept { return __v._M_v == 0; }
    friend constexpr bool operator<(strong_ordering __v, __zero_only) noexcept { return __v._M_v < 0; }
    friend constexpr bool operator>(strong_ordering __v, __zero_only) noexcept { return __v._M_v > 0; }
    friend constexpr bool operator<=(strong_ordering __v, __zero_only) noexcept { return __v._M_v <= 0; }
    friend constexpr bool operator>=(strong_ordering __v, __zero_only) noexcept { return __v._M_v >= 0; }
    friend constexpr bool operator<(__zero_only, strong_ordering __v) noexcept { return __v._M_v > 0; }
    friend constexpr bool operator>(__zero_only, strong_ordering __v) noexcept { return __v._M_v < 0; }
    friend constexpr bool operator<=(__zero_only, strong_ordering __v) noexcept { return __v._M_v >= 0; }
    friend constexpr bool operator>=(__zero_only, strong_ordering __v) noexcept { return __v._M_v <= 0; }
#ifdef _CXX_SPACESHIP
    friend constexpr bool operator==(strong_ordering, strong_ordering) noexcept = default;
    friend constexpr strong_ordering operator<=>(strong_ordering __v, __zero_only) noexcept { return __v; }
    friend constexpr strong_ordering operator<=>(__zero_only, strong_ordering __v) noexcept { return strong_ordering(-__v._M_v); }
#else
    friend constexpr bool operator==(strong_ordering __a, strong_ordering __b) noexcept { return __a._M_v == __b._M_v; }
    friend constexpr bool operator!=(strong_ordering __a, strong_ordering __b) noexcept { return __a._M_v != __b._M_v; }
    friend constexpr bool operator!=(strong_ordering __v, __zero_only) noexcept { return __v._M_v != 0; }
#endif
};
inline constexpr strong_ordering strong_ordering::less(-1);
inline constexpr strong_ordering strong_ordering::equal(0);
inline constexpr strong_ordering strong_ordering::equivalent(0);
inline constexpr strong_ordering strong_ordering::greater(1);

constexpr bool is_eq(partial_ordering __c) noexcept { return __c == 0; }
constexpr bool is_neq(partial_ordering __c) noexcept { return !(__c == 0); }
constexpr bool is_lt(partial_ordering __c) noexcept { return __c < 0; }
constexpr bool is_lteq(partial_ordering __c) noexcept { return __c <= 0; }
constexpr bool is_gt(partial_ordering __c) noexcept { return __c > 0; }
constexpr bool is_gteq(partial_ordering __c) noexcept { return __c >= 0; }

/* the weakest of several */
template<class...> struct common_comparison_category { using type = void; };
template<> struct common_comparison_category<> { using type = strong_ordering; };
template<class _Tp> struct __cmp_rank { static constexpr int value = is_same_v<_Tp, strong_ordering> ? 0 : is_same_v<_Tp, weak_ordering> ? 1 : is_same_v<_Tp, partial_ordering> ? 2 : 3; };
template<int> struct __cmp_of_rank { using type = void; };
template<> struct __cmp_of_rank<0> { using type = strong_ordering; };
template<> struct __cmp_of_rank<1> { using type = weak_ordering; };
template<> struct __cmp_of_rank<2> { using type = partial_ordering; };
template<class _Tp, class... _Rest> struct common_comparison_category<_Tp, _Rest...>
    : __cmp_of_rank<(__cmp_rank<_Tp>::value > __cmp_rank<typename common_comparison_category<_Rest...>::type>::value ? __cmp_rank<_Tp>::value : __cmp_rank<typename common_comparison_category<_Rest...>::type>::value)> {};
template<class... _Ts> using common_comparison_category_t = typename common_comparison_category<_Ts...>::type;

#ifdef _CXX_SPACESHIP
template<class _Tp, class _Up = _Tp, class = void> struct compare_three_way_result {};
template<class _Tp, class _Up> struct compare_three_way_result<_Tp, _Up, void_t<decltype(std::declval<const remove_reference_t<_Tp> &>() <=> std::declval<const remove_reference_t<_Up> &>())>>
{ using type = decltype(std::declval<const remove_reference_t<_Tp> &>() <=> std::declval<const remove_reference_t<_Up> &>()); };
template<class _Tp, class _Up = _Tp> using compare_three_way_result_t = typename compare_three_way_result<_Tp, _Up>::type;

struct compare_three_way {
    template<class _Tp, class _Up> constexpr auto operator()(_Tp &&__a, _Up &&__b) const noexcept(noexcept(static_cast<_Tp &&>(__a) <=> static_cast<_Up &&>(__b)))
        -> decltype(static_cast<_Tp &&>(__a) <=> static_cast<_Up &&>(__b)) { return static_cast<_Tp &&>(__a) <=> static_cast<_Up &&>(__b); }
    using is_transparent = void;
};

/* a <=> b, or for types that only have < : -1, 0, 1 made of it (the standard's synth-three-way) */
template<class _Tp, class _Up, class = void> struct __has_3way : false_type {};
template<class _Tp, class _Up> struct __has_3way<_Tp, _Up, void_t<compare_three_way_result_t<_Tp, _Up>>> : true_type {};
struct __synth3 {
    template<class _Tp, class _Up, class = void_t<decltype(bool(std::declval<const _Tp &>() < std::declval<const _Up &>()), bool(std::declval<const _Up &>() < std::declval<const _Tp &>()))>> constexpr auto operator()(const _Tp &__a, const _Up &__b) const
    {
        if constexpr (__has_3way<_Tp, _Up>::value) return __a <=> __b;
        else {
            if (__a < __b) return weak_ordering::less;
            if (__b < __a) return weak_ordering::greater;
            return weak_ordering::equivalent;
        }
    }
};
inline constexpr __synth3 __synth3way{};
template<class _Tp, class _Up = _Tp> using __synth3_t = decltype(std::__synth3way(std::declval<const _Tp &>(), std::declval<const _Up &>()));

/* the total order of IEEE numbers: -0 before +0, NaNs at the ends */
struct __strong_order_fn {
    template<class _Tp, class _Up> constexpr strong_ordering operator()(const _Tp &__a, const _Up &__b) const
    {
        if constexpr (is_floating_point_v<_Tp>) {
            partial_ordering __c = __a <=> __b;
            if (__c == partial_ordering::less) return strong_ordering::less;
            if (__c == partial_ordering::greater) return strong_ordering::greater;
            bool __sa = __builtin_signbit(__a), __sb = __builtin_signbit(__b);
            if (__c == partial_ordering::equivalent) return __sa == __sb ? strong_ordering::equal : __sa ? strong_ordering::less : strong_ordering::greater;
            bool __na = __a != __a, __nb = __b != __b;
            if (__na && __nb) return __sa == __sb ? strong_ordering::equal : __sa ? strong_ordering::less : strong_ordering::greater;
            return __na ? (__sa ? strong_ordering::less : strong_ordering::greater) : (__sb ? strong_ordering::greater : strong_ordering::less);
        } else return __a <=> __b;
    }
};
struct __weak_order_fn {
    template<class _Tp, class _Up> constexpr weak_ordering operator()(const _Tp &__a, const _Up &__b) const
    {
        if constexpr (is_floating_point_v<_Tp>) return __a == __b ? weak_ordering::equivalent : weak_ordering(__strong_order_fn()(__a, __b));
        else return __a <=> __b;
    }
};
struct __partial_order_fn { template<class _Tp, class _Up> constexpr partial_ordering operator()(const _Tp &__a, const _Up &__b) const { return __a <=> __b; } };
inline constexpr __strong_order_fn strong_order{};
inline constexpr __weak_order_fn weak_order{};
inline constexpr __partial_order_fn partial_order{};
#endif

}
#endif

#endif
