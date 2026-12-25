/* cxx/iterconc.h -- C++20's view of iterators: the concepts, ranges::next and its like, iterators with an end of
 * another type (part of <iterator>) */
#ifndef _CXX_ITERCONC_H
#define _CXX_ITERCONC_H

#include <cxx/config.h>
#ifdef _CXX_CONCEPTS
#include <concepts>
#include <cxx/iter.h>
#include <cxx/func.h>
#include <cxx/alloc.h>

namespace std {

/* the most an iterator can do; whether it really can, the concepts look at themselves */
template<class _It> constexpr auto __most_of()
{
    if constexpr (is_pointer_v<_It>) return contiguous_iterator_tag();
    else if constexpr (requires { typename iterator_traits<_It>::iterator_concept; }) return typename iterator_traits<_It>::iterator_concept();
    else if constexpr (requires { typename _It::iterator_concept; }) return typename _It::iterator_concept();
    else if constexpr (!requires { typename iterator_traits<_It>::__plain; } && requires { typename iterator_traits<_It>::iterator_category; }) return typename iterator_traits<_It>::iterator_category();
    else if constexpr (requires { typename _It::iterator_category; }) return typename _It::iterator_category();
    else return random_access_iterator_tag();
}
template<class _It> using __iter_most = decltype(std::__most_of<_It>());
template<class _It, class _Cat> concept __at_least = derived_from<__iter_most<_It>, _Cat>;

/* ------------------------------------------------------------------ ranges::iter_move, ranges::swap, ranges::iter_swap */
namespace ranges {
namespace __move_it {
void iter_move();
template<class _Tp> concept __own = (is_class_v<remove_cvref_t<_Tp>> || is_union_v<remove_cvref_t<_Tp>> || is_enum_v<remove_cvref_t<_Tp>>) && requires(_Tp &&__t) { iter_move(static_cast<_Tp &&>(__t)); };
struct __fn {
    template<class _It> requires (__own<_It> || requires(_It &&__i) { *static_cast<_It &&>(__i); }) constexpr decltype(auto) operator()(_It &&__i) const
    {
        if constexpr (__own<_It>) return iter_move(static_cast<_It &&>(__i));
        else if constexpr (is_lvalue_reference_v<decltype(*static_cast<_It &&>(__i))>) return std::move(*static_cast<_It &&>(__i));
        else return *static_cast<_It &&>(__i);
    }
};
}
namespace __swap_it {
using std::swap;
struct __fn { template<class _Tp, class _Up> requires requires(_Tp &&__a, _Up &&__b) { swap(static_cast<_Tp &&>(__a), static_cast<_Up &&>(__b)); } constexpr void operator()(_Tp &&__a, _Up &&__b) const { swap(static_cast<_Tp &&>(__a), static_cast<_Up &&>(__b)); } };
}
/* the names stand in a namespace of their own: classes of ranges may have friends with the same names */
inline namespace __names {
inline constexpr __move_it::__fn iter_move{};
inline constexpr __swap_it::__fn swap{};
}
}
template<class _It> requires requires(_It &__i) { ranges::iter_move(__i); } using iter_rvalue_reference_t = decltype(ranges::iter_move(std::declval<_It &>()));

/* ------------------------------------------------------------------ the concepts */
template<class _Tp> concept __referable = requires(_Tp &) { true; };
template<class _In> concept __readable = requires(const _In __i) {
    typename iter_value_t<_In>; typename iter_reference_t<_In>; typename iter_rvalue_reference_t<_In>;
    { *__i } -> same_as<iter_reference_t<_In>>; { ranges::iter_move(__i) } -> same_as<iter_rvalue_reference_t<_In>>;
} && common_reference_with<iter_reference_t<_In> &&, iter_value_t<_In> &> && common_reference_with<iter_reference_t<_In> &&, iter_rvalue_reference_t<_In> &&> && common_reference_with<iter_rvalue_reference_t<_In> &&, const iter_value_t<_In> &>;
template<class _In> concept indirectly_readable = __readable<remove_cvref_t<_In>>;
template<indirectly_readable _Tp> using iter_common_reference_t = common_reference_t<iter_reference_t<_Tp>, iter_value_t<_Tp> &>;
template<class _Out, class _Tp> concept indirectly_writable = requires(_Out &&__o, _Tp &&__t) {
    *__o = static_cast<_Tp &&>(__t); *static_cast<_Out &&>(__o) = static_cast<_Tp &&>(__t);
    const_cast<const iter_reference_t<_Out> &&>(*__o) = static_cast<_Tp &&>(__t); const_cast<const iter_reference_t<_Out> &&>(*static_cast<_Out &&>(__o)) = static_cast<_Tp &&>(__t); };
template<class _It> concept weakly_incrementable = movable<_It> && requires(_It __i) { typename iter_difference_t<_It>; requires signed_integral<iter_difference_t<_It>>; { ++__i } -> same_as<_It &>; __i++; };
template<class _It> concept incrementable = regular<_It> && weakly_incrementable<_It> && requires(_It __i) { { __i++ } -> same_as<_It>; };
template<class _It> concept input_or_output_iterator = requires(_It __i) { { *__i } -> __referable; } && weakly_incrementable<_It>;
template<class _End, class _It> concept sentinel_for = semiregular<_End> && input_or_output_iterator<_It> && __eq_with<_End, _It>;
template<class _End, class _It> inline constexpr bool disable_sized_sentinel_for = false;
template<class _End, class _It> concept sized_sentinel_for = sentinel_for<_End, _It> && !disable_sized_sentinel_for<remove_cv_t<_End>, remove_cv_t<_It>>
    && requires(const _It &__i, const _End &__e) { { __e - __i } -> same_as<iter_difference_t<_It>>; { __i - __e } -> same_as<iter_difference_t<_It>>; };
template<class _It> concept input_iterator = input_or_output_iterator<_It> && indirectly_readable<_It> && __at_least<_It, input_iterator_tag>;
template<class _It, class _Tp> concept output_iterator = input_or_output_iterator<_It> && indirectly_writable<_It, _Tp> && requires(_It __i, _Tp &&__t) { *__i++ = static_cast<_Tp &&>(__t); };
template<class _It> concept forward_iterator = input_iterator<_It> && __at_least<_It, forward_iterator_tag> && incrementable<_It> && sentinel_for<_It, _It>;
template<class _It> concept bidirectional_iterator = forward_iterator<_It> && __at_least<_It, bidirectional_iterator_tag> && requires(_It __i) { { --__i } -> same_as<_It &>; { __i-- } -> same_as<_It>; };
template<class _It> concept random_access_iterator = bidirectional_iterator<_It> && __at_least<_It, random_access_iterator_tag> && totally_ordered<_It> && sized_sentinel_for<_It, _It>
    && requires(_It __i, const _It __j, const iter_difference_t<_It> __n) { { __i += __n } -> same_as<_It &>; { __j + __n } -> same_as<_It>; { __n + __j } -> same_as<_It>; { __i -= __n } -> same_as<_It &>; { __j - __n } -> same_as<_It>; { __j[__n] } -> same_as<iter_reference_t<_It>>; };
template<class _It> concept contiguous_iterator = random_access_iterator<_It> && __at_least<_It, contiguous_iterator_tag> && is_lvalue_reference_v<iter_reference_t<_It>> && same_as<iter_value_t<_It>, remove_cvref_t<iter_reference_t<_It>>>
    && requires(const _It &__i) { { std::to_address(__i) } -> same_as<add_pointer_t<iter_reference_t<_It>>>; };

/* ------------------------------------------------------------------ functions called with what iterators give */
template<class _Fn, class... _Is> requires (indirectly_readable<_Is> && ...) && invocable<_Fn, iter_reference_t<_Is>...> using indirect_result_t = invoke_result_t<_Fn, iter_reference_t<_Is>...>;
template<class _Fn, class _It> concept indirectly_unary_invocable = indirectly_readable<_It> && copy_constructible<_Fn> && invocable<_Fn &, iter_value_t<_It> &> && invocable<_Fn &, iter_reference_t<_It>>
    && common_reference_with<invoke_result_t<_Fn &, iter_value_t<_It> &>, invoke_result_t<_Fn &, iter_reference_t<_It>>>;
template<class _Fn, class _It> concept indirectly_regular_unary_invocable = indirectly_unary_invocable<_Fn, _It>;
template<class _Fn, class _It> concept indirect_unary_predicate = indirectly_readable<_It> && copy_constructible<_Fn> && predicate<_Fn &, iter_value_t<_It> &> && predicate<_Fn &, iter_reference_t<_It>>;
template<class _Fn, class _Ia, class _Ib> concept indirect_binary_predicate = indirectly_readable<_Ia> && indirectly_readable<_Ib> && copy_constructible<_Fn> && predicate<_Fn &, iter_value_t<_Ia> &, iter_value_t<_Ib> &>
    && predicate<_Fn &, iter_value_t<_Ia> &, iter_reference_t<_Ib>> && predicate<_Fn &, iter_reference_t<_Ia>, iter_value_t<_Ib> &> && predicate<_Fn &, iter_reference_t<_Ia>, iter_reference_t<_Ib>>;
template<class _Fn, class _Ia, class _Ib = _Ia> concept indirect_equivalence_relation = indirectly_readable<_Ia> && indirectly_readable<_Ib> && copy_constructible<_Fn> && equivalence_relation<_Fn &, iter_value_t<_Ia> &, iter_value_t<_Ib> &>
    && equivalence_relation<_Fn &, iter_value_t<_Ia> &, iter_reference_t<_Ib>> && equivalence_relation<_Fn &, iter_reference_t<_Ia>, iter_value_t<_Ib> &> && equivalence_relation<_Fn &, iter_reference_t<_Ia>, iter_reference_t<_Ib>>;
template<class _Fn, class _Ia, class _Ib = _Ia> concept indirect_strict_weak_order = indirectly_readable<_Ia> && indirectly_readable<_Ib> && copy_constructible<_Fn> && strict_weak_order<_Fn &, iter_value_t<_Ia> &, iter_value_t<_Ib> &>
    && strict_weak_order<_Fn &, iter_value_t<_Ia> &, iter_reference_t<_Ib>> && strict_weak_order<_Fn &, iter_reference_t<_Ia>, iter_value_t<_Ib> &> && strict_weak_order<_Fn &, iter_reference_t<_Ia>, iter_reference_t<_Ib>>;

template<class _It, class _Pj> struct __projected { struct type { using value_type = remove_cvref_t<indirect_result_t<_Pj &, _It>>; indirect_result_t<_Pj &, _It> operator*() const; }; };
template<weakly_incrementable _It, class _Pj> struct __projected<_It, _Pj> { struct type { using value_type = remove_cvref_t<indirect_result_t<_Pj &, _It>>; using difference_type = iter_difference_t<_It>; indirect_result_t<_Pj &, _It> operator*() const; }; };
template<indirectly_readable _It, indirectly_regular_unary_invocable<_It> _Pj> using projected = typename __projected<_It, _Pj>::type;

template<class _In, class _Out> concept indirectly_movable = indirectly_readable<_In> && indirectly_writable<_Out, iter_rvalue_reference_t<_In>>;
template<class _In, class _Out> concept indirectly_movable_storable = indirectly_movable<_In, _Out> && indirectly_writable<_Out, iter_value_t<_In>> && movable<iter_value_t<_In>> && constructible_from<iter_value_t<_In>, iter_rvalue_reference_t<_In>>
    && assignable_from<iter_value_t<_In> &, iter_rvalue_reference_t<_In>>;
template<class _In, class _Out> concept indirectly_copyable = indirectly_readable<_In> && indirectly_writable<_Out, iter_reference_t<_In>>;
template<class _In, class _Out> concept indirectly_copyable_storable = indirectly_copyable<_In, _Out> && indirectly_writable<_Out, iter_value_t<_In> &> && indirectly_writable<_Out, const iter_value_t<_In> &> && indirectly_writable<_Out, iter_value_t<_In> &&>
    && indirectly_writable<_Out, const iter_value_t<_In> &&> && copyable<iter_value_t<_In>> && constructible_from<iter_value_t<_In>, iter_reference_t<_In>> && assignable_from<iter_value_t<_In> &, iter_reference_t<_In>>;

namespace ranges {
namespace __iter_swap {
void iter_swap();
template<class _Ta, class _Tb> concept __own = requires(_Ta &&__a, _Tb &&__b) { iter_swap(static_cast<_Ta &&>(__a), static_cast<_Tb &&>(__b)); };
template<class _Ta, class _Tb> concept __by_swap = is_lvalue_reference_v<iter_reference_t<_Ta>> && is_lvalue_reference_v<iter_reference_t<_Tb>> && swappable_with<iter_reference_t<_Ta>, iter_reference_t<_Tb>>;
struct __fn {
    template<class _Ta, class _Tb> requires (__own<_Ta, _Tb> || __by_swap<_Ta, _Tb> || (indirectly_movable_storable<_Ta, _Tb> && indirectly_movable_storable<_Tb, _Ta>)) constexpr void operator()(_Ta &&__a, _Tb &&__b) const
    {
        if constexpr (__own<_Ta, _Tb>) iter_swap(static_cast<_Ta &&>(__a), static_cast<_Tb &&>(__b));
        else if constexpr (__by_swap<_Ta, _Tb>) ranges::swap(*__a, *__b);
        else {
            iter_value_t<_Ta> __t(ranges::iter_move(__a));
            *__a = ranges::iter_move(__b);
            *__b = std::move(__t);
        }
    }
};
}
inline namespace __names { inline constexpr __iter_swap::__fn iter_swap{}; }

/* the comparisons as objects */
#define _CXX_RANGE_CMP(__name, __op) struct __name { using is_transparent = void; template<class _Tp, class _Up> constexpr bool operator()(_Tp &&__t, _Up &&__u) const noexcept(noexcept(static_cast<_Tp &&>(__t) __op static_cast<_Up &&>(__u))) { return static_cast<_Tp &&>(__t) __op static_cast<_Up &&>(__u); } };
_CXX_RANGE_CMP(equal_to, ==)
_CXX_RANGE_CMP(not_equal_to, !=)
_CXX_RANGE_CMP(less, <)
_CXX_RANGE_CMP(greater, >)
_CXX_RANGE_CMP(less_equal, <=)
_CXX_RANGE_CMP(greater_equal, >=)
#undef _CXX_RANGE_CMP

/* ------------------------------------------------------------------ walking */
struct __advance {
    template<input_or_output_iterator _It> constexpr void operator()(_It &__i, iter_difference_t<_It> __n) const
    {
        if constexpr (random_access_iterator<_It>) __i += __n;
        else {
            for (; __n > 0; --__n) ++__i;
            if constexpr (bidirectional_iterator<_It>) for (; __n < 0; ++__n) --__i;
        }
    }
    template<input_or_output_iterator _It, sentinel_for<_It> _End> constexpr void operator()(_It &__i, _End __e) const
    {
        if constexpr (assignable_from<_It &, _End>) __i = std::move(__e);
        else if constexpr (sized_sentinel_for<_End, _It>) (*this)(__i, __e - __i);
        else while (__i != __e) ++__i;
    }
    template<input_or_output_iterator _It, sentinel_for<_It> _End> constexpr iter_difference_t<_It> operator()(_It &__i, iter_difference_t<_It> __n, _End __e) const     /* gives what is left of n */
    {
        if constexpr (sized_sentinel_for<_End, _It>) {
            const iter_difference_t<_It> __d = __e - __i;
            if (__n < 0 ? __n <= __d && __d != 0 : __n >= __d) { (*this)(__i, __e); return __n - __d; }
            (*this)(__i, __n);
            return 0;
        } else {
            for (; __n > 0 && __i != __e; --__n) ++__i;
            if constexpr (bidirectional_iterator<_It>) for (; __n < 0 && __i != __e; ++__n) --__i;
            return __n;
        }
    }
};
inline constexpr __advance advance{};
struct __next {
    template<input_or_output_iterator _It> constexpr _It operator()(_It __i) const { ++__i; return __i; }
    template<input_or_output_iterator _It> constexpr _It operator()(_It __i, iter_difference_t<_It> __n) const { ranges::advance(__i, __n); return __i; }
    template<input_or_output_iterator _It, sentinel_for<_It> _End> constexpr _It operator()(_It __i, _End __e) const { ranges::advance(__i, __e); return __i; }
    template<input_or_output_iterator _It, sentinel_for<_It> _End> constexpr _It operator()(_It __i, iter_difference_t<_It> __n, _End __e) const { ranges::advance(__i, __n, __e); return __i; }
};
inline constexpr __next next{};
struct __prev {
    template<bidirectional_iterator _It> constexpr _It operator()(_It __i) const { --__i; return __i; }
    template<bidirectional_iterator _It> constexpr _It operator()(_It __i, iter_difference_t<_It> __n) const { ranges::advance(__i, -__n); return __i; }
    template<bidirectional_iterator _It> constexpr _It operator()(_It __i, iter_difference_t<_It> __n, _It __b) const { ranges::advance(__i, -__n, __b); return __i; }
};
inline constexpr __prev prev{};
}

template<class _Ia, class _Ib = _Ia> concept indirectly_swappable = indirectly_readable<_Ia> && indirectly_readable<_Ib> && requires(const _Ia __a, const _Ib __b)
    { ranges::iter_swap(__a, __a); ranges::iter_swap(__b, __b); ranges::iter_swap(__a, __b); ranges::iter_swap(__b, __a); };
template<class _Ia, class _Ib, class _Rp, class _Pa = identity, class _Pb = identity> concept indirectly_comparable = indirect_binary_predicate<_Rp, projected<_Ia, _Pa>, projected<_Ib, _Pb>>;
template<class _It> concept permutable = forward_iterator<_It> && indirectly_movable_storable<_It, _It> && indirectly_swappable<_It, _It>;
template<class _Ia, class _Ib, class _Out, class _Cmp = ranges::less, class _Pa = identity, class _Pb = identity> concept mergeable = input_iterator<_Ia> && input_iterator<_Ib> && weakly_incrementable<_Out> && indirectly_copyable<_Ia, _Out>
    && indirectly_copyable<_Ib, _Out> && indirect_strict_weak_order<_Cmp, projected<_Ia, _Pa>, projected<_Ib, _Pb>>;
template<class _It, class _Cmp = ranges::less, class _Pj = identity> concept sortable = permutable<_It> && indirect_strict_weak_order<_Cmp, projected<_It, _Pj>>;

/* ------------------------------------------------------------------ an iterator and how many are left */
struct __writes { using value_type = void; using iterator_category = output_iterator_tag; };
template<input_or_output_iterator _It> class counted_iterator {
    _It _M_i = _It();
    iter_difference_t<_It> _M_n = 0;
    template<input_or_output_iterator> friend class counted_iterator;
public:
    using iterator_type = _It;
    using value_type = typename conditional_t<indirectly_readable<_It>, __iter20<_It>, __writes>::value_type;
    using difference_type = iter_difference_t<_It>;
    using iterator_concept = __iter_most<_It>;
    using iterator_category = typename conditional_t<__iter_is<_It, input_iterator_tag>, iterator_traits<_It>, __writes>::iterator_category;
    using pointer = void;
    using reference = iter_reference_t<_It>;
    constexpr counted_iterator() requires default_initializable<_It> = default;
    constexpr counted_iterator(_It __i, difference_type __n) : _M_i(std::move(__i)), _M_n(__n) {}
    template<class _Up> requires (!is_same_v<_Up, _It> && convertible_to<const _Up &, _It>) constexpr counted_iterator(const counted_iterator<_Up> &__c) : _M_i(__c._M_i), _M_n(__c._M_n) {}
    constexpr const _It &base() const & noexcept { return _M_i; }
    constexpr _It base() && { return std::move(_M_i); }
    constexpr difference_type count() const noexcept { return _M_n; }
    constexpr decltype(auto) operator*() { return *_M_i; }
    constexpr decltype(auto) operator*() const requires requires(const _It &__i) { *__i; } { return *_M_i; }
    constexpr auto operator->() const noexcept requires contiguous_iterator<_It> { return std::to_address(_M_i); }
    constexpr decltype(auto) operator[](difference_type __n) const requires random_access_iterator<_It> { return _M_i[__n]; }
    constexpr counted_iterator &operator++() { ++_M_i; --_M_n; return *this; }
    constexpr decltype(auto) operator++(int) { --_M_n; return _M_i++; }
    constexpr counted_iterator operator++(int) requires forward_iterator<_It> { counted_iterator __t = *this; ++*this; return __t; }
    constexpr counted_iterator &operator--() requires bidirectional_iterator<_It> { --_M_i; ++_M_n; return *this; }
    constexpr counted_iterator operator--(int) requires bidirectional_iterator<_It> { counted_iterator __t = *this; --*this; return __t; }
    constexpr counted_iterator &operator+=(difference_type __n) requires random_access_iterator<_It> { _M_i += __n; _M_n -= __n; return *this; }
    constexpr counted_iterator &operator-=(difference_type __n) requires random_access_iterator<_It> { _M_i -= __n; _M_n += __n; return *this; }
    constexpr counted_iterator operator+(difference_type __n) const requires random_access_iterator<_It> { return counted_iterator(_M_i + __n, _M_n - __n); }
    constexpr counted_iterator operator-(difference_type __n) const requires random_access_iterator<_It> { return counted_iterator(_M_i - __n, _M_n + __n); }
    friend constexpr counted_iterator operator+(difference_type __n, const counted_iterator &__c) requires random_access_iterator<_It> { return __c + __n; }
    template<common_with<_It> _Up> friend constexpr iter_difference_t<_Up> operator-(const counted_iterator &__a, const counted_iterator<_Up> &__b) { return __b.count() - __a._M_n; }
    friend constexpr difference_type operator-(const counted_iterator &__c, default_sentinel_t) { return -__c._M_n; }
    friend constexpr difference_type operator-(default_sentinel_t, const counted_iterator &__c) { return __c._M_n; }
    template<common_with<_It> _Up> friend constexpr bool operator==(const counted_iterator &__a, const counted_iterator<_Up> &__b) { return __a._M_n == __b.count(); }
    friend constexpr bool operator==(const counted_iterator &__c, default_sentinel_t) { return __c._M_n == 0; }
    template<common_with<_It> _Up> friend constexpr strong_ordering operator<=>(const counted_iterator &__a, const counted_iterator<_Up> &__b) { return __b.count() <=> __a._M_n; }
    friend constexpr decltype(auto) iter_move(const counted_iterator &__c) requires input_iterator<_It> { return ranges::iter_move(__c._M_i); }
    template<indirectly_swappable<_It> _Up> friend constexpr void iter_swap(const counted_iterator &__a, const counted_iterator<_Up> &__b) { ranges::iter_swap(__a._M_i, __b.base()); }
};

/* ------------------------------------------------------------------ one type for an iterator and its end, for older algorithms */
template<input_or_output_iterator _It, sentinel_for<_It> _End> requires (!same_as<_It, _End> && copyable<_It>) class common_iterator {
    _It _M_i = _It();
    _End _M_e = _End();
    bool _M_at_end = false;
    template<input_or_output_iterator _Up, sentinel_for<_Up> _Ue> requires (!same_as<_Up, _Ue> && copyable<_Up>) friend class common_iterator;
    struct __arrow { iter_value_t<_It> _M_v; constexpr const iter_value_t<_It> *operator->() const noexcept { return std::addressof(_M_v); } };
public:
    using value_type = iter_value_t<_It>;
    using difference_type = iter_difference_t<_It>;
    using iterator_concept = conditional_t<forward_iterator<_It>, forward_iterator_tag, input_iterator_tag>;
    using iterator_category = conditional_t<__iter_is<_It, forward_iterator_tag> && is_reference_v<iter_reference_t<_It>>, forward_iterator_tag, input_iterator_tag>;
    using pointer = void;
    using reference = iter_reference_t<_It>;
    constexpr common_iterator() requires default_initializable<_It> = default;
    constexpr common_iterator(_It __i) : _M_i(std::move(__i)) {}
    constexpr common_iterator(_End __e) : _M_e(std::move(__e)), _M_at_end(true) {}
    template<class _Up, class _Ue> requires (convertible_to<const _Up &, _It> && convertible_to<const _Ue &, _End> && !(is_same_v<_Up, _It> && is_same_v<_Ue, _End>))
    constexpr common_iterator(const common_iterator<_Up, _Ue> &__c) : _M_i(__c._M_i), _M_e(__c._M_e), _M_at_end(__c._M_at_end) {}
    constexpr decltype(auto) operator*() { return *_M_i; }
    constexpr decltype(auto) operator*() const requires requires(const _It &__i) { *__i; } { return *_M_i; }
    constexpr auto operator->() const requires indirectly_readable<const _It>
    {
        if constexpr (is_pointer_v<_It> || requires(const _It &__i) { __i.operator->(); }) return _M_i;
        else if constexpr (is_reference_v<iter_reference_t<_It>>) { auto &&__t = *_M_i; return std::addressof(__t); }
        else return __arrow{*_M_i};
    }
    constexpr common_iterator &operator++() { ++_M_i; return *this; }
    constexpr decltype(auto) operator++(int)
    {
        if constexpr (forward_iterator<_It>) { common_iterator __t = *this; ++*this; return __t; }
        else return _M_i++;
    }
    template<class _Up, sentinel_for<_It> _Ue> requires sentinel_for<_End, _Up> friend constexpr bool operator==(const common_iterator &__a, const common_iterator<_Up, _Ue> &__b)
    {
        if (__a._M_at_end && __b._M_at_end) return true;
        if (__a._M_at_end) return __b._M_i == __a._M_e;
        if (__b._M_at_end) return __a._M_i == __b._M_e;
        if constexpr (equality_comparable_with<_It, _Up>) return __a._M_i == __b._M_i; else return true;
    }
    template<sized_sentinel_for<_It> _Up, sized_sentinel_for<_It> _Ue> requires sized_sentinel_for<_End, _Up> friend constexpr difference_type operator-(const common_iterator &__a, const common_iterator<_Up, _Ue> &__b)
    {
        if (__a._M_at_end) return __b._M_at_end ? 0 : __a._M_e - __b._M_i;
        return __b._M_at_end ? __a._M_i - __b._M_e : __a._M_i - __b._M_i;
    }
    friend constexpr decltype(auto) iter_move(const common_iterator &__c) requires input_iterator<_It> { return ranges::iter_move(__c._M_i); }
};

/* a last piece of move_iterator: its end may be of another type */
template<semiregular _End> class move_sentinel {
    _End _M_e = _End();
public:
    constexpr move_sentinel() = default;
    constexpr explicit move_sentinel(_End __e) : _M_e(std::move(__e)) {}
    template<class _Up> requires convertible_to<const _Up &, _End> constexpr move_sentinel(const move_sentinel<_Up> &__m) : _M_e(__m.base()) {}
    constexpr _End base() const { return _M_e; }
    template<sentinel_for<_End> _It> friend constexpr bool operator==(const move_iterator<_It> &__i, const move_sentinel &__e) { return __i.base() == __e._M_e; }
};

}

#endif
#endif
