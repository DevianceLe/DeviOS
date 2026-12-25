/* cxx/rangebase.h -- what a range is: ranges::begin, end, size and data, the concepts, subrange and dangling (part of
 * <ranges>; the ranges:: algorithms need it too) */
#ifndef _CXX_RANGEBASE_H
#define _CXX_RANGEBASE_H

#include <cxx/config.h>
#ifdef _CXX_CONCEPTS
#include <cxx/iterconc.h>
#include <cxx/pair.h>

namespace std {

template<class, class> class basic_string_view;
template<class, size_t> class span;

namespace ranges {

template<class _Rg> inline constexpr bool enable_borrowed_range = false;
template<class _Rg> inline constexpr bool disable_sized_range = false;
/* its iterators stay good when the range itself is gone */
template<class _Rg> concept __keeps = is_lvalue_reference_v<_Rg> || enable_borrowed_range<remove_cvref_t<_Rg>>;
template<class _Rg> concept __arr = is_array_v<remove_reference_t<_Rg>>;
template<class _Rg> concept __cls = is_class_v<remove_cvref_t<_Rg>> || is_union_v<remove_cvref_t<_Rg>> || is_enum_v<remove_cvref_t<_Rg>>;

/* ------------------------------------------------------------------ begin and its like: a member, or a function next to the class */
namespace __acc {
void begin(); void end(); void rbegin(); void rend(); void size();
template<class _Rg> concept __mem_begin = requires(_Rg &__r) { requires input_or_output_iterator<decay_t<decltype(__r.begin())>>; };
template<class _Rg> concept __own_begin = __cls<_Rg> && requires(_Rg &__r) { requires input_or_output_iterator<decay_t<decltype(begin(__r))>>; };
struct __begin {
    template<class _Rg> requires (__keeps<_Rg> && (__arr<_Rg> || __mem_begin<_Rg> || __own_begin<_Rg>)) constexpr auto operator()(_Rg &&__r) const
    {
        if constexpr (__arr<_Rg>) return __r + 0;
        else if constexpr (__mem_begin<_Rg>) return __r.begin();
        else return begin(__r);
    }
};
template<class _Rg> using __begin_t = decltype(__begin()(std::declval<_Rg &>()));
template<class _Rg> concept __mem_end = requires(_Rg &__r) { requires sentinel_for<decay_t<decltype(__r.end())>, __begin_t<_Rg>>; };
template<class _Rg> concept __own_end = __cls<_Rg> && requires(_Rg &__r) { requires sentinel_for<decay_t<decltype(end(__r))>, __begin_t<_Rg>>; };
struct __end {
    template<class _Rg> requires (__keeps<_Rg> && (is_bounded_array_v<remove_reference_t<_Rg>> || __mem_end<_Rg> || __own_end<_Rg>)) constexpr auto operator()(_Rg &&__r) const
    {
        if constexpr (__arr<_Rg>) return __r + extent_v<remove_reference_t<_Rg>>;
        else if constexpr (__mem_end<_Rg>) return __r.end();
        else return end(__r);
    }
};
template<class _Rg> using __end_t = decltype(__end()(std::declval<_Rg &>()));
template<class _Rg> concept __mem_rbegin = requires(_Rg &__r) { requires input_or_output_iterator<decay_t<decltype(__r.rbegin())>>; };
template<class _Rg> concept __own_rbegin = __cls<_Rg> && requires(_Rg &__r) { requires input_or_output_iterator<decay_t<decltype(rbegin(__r))>>; };
template<class _Rg> concept __both_ways = bidirectional_iterator<__begin_t<_Rg>> && same_as<__begin_t<_Rg>, __end_t<_Rg>>;
struct __rbegin {
    template<class _Rg> requires (__keeps<_Rg> && (__mem_rbegin<_Rg> || __own_rbegin<_Rg> || __both_ways<_Rg>)) constexpr auto operator()(_Rg &&__r) const
    {
        if constexpr (__mem_rbegin<_Rg>) return __r.rbegin();
        else if constexpr (__own_rbegin<_Rg>) return rbegin(__r);
        else return std::make_reverse_iterator(__end()(__r));
    }
};
struct __rend {
    template<class _Rg> requires (__keeps<_Rg> && (__mem_rbegin<_Rg> || __own_rbegin<_Rg> || __both_ways<_Rg>)) constexpr auto operator()(_Rg &&__r) const
    {
        if constexpr (__mem_rbegin<_Rg>) return __r.rend();
        else if constexpr (__own_rbegin<_Rg>) return rend(__r);
        else return std::make_reverse_iterator(__begin()(__r));
    }
};
template<class _Tp> concept __int = integral<_Tp> && !same_as<_Tp, bool>;
template<class _Rg> concept __mem_size = !disable_sized_range<remove_cvref_t<_Rg>> && requires(_Rg &__r) { requires __int<decay_t<decltype(__r.size())>>; };
template<class _Rg> concept __own_size = __cls<_Rg> && !disable_sized_range<remove_cvref_t<_Rg>> && requires(_Rg &__r) { requires __int<decay_t<decltype(size(__r))>>; };
template<class _Rg> concept __dist_size = forward_iterator<__begin_t<_Rg>> && sized_sentinel_for<__end_t<_Rg>, __begin_t<_Rg>>;
struct __size {
    template<class _Rg> requires (is_bounded_array_v<remove_reference_t<_Rg>> || __mem_size<_Rg> || __own_size<_Rg> || __dist_size<_Rg>) constexpr auto operator()(_Rg &&__r) const
    {
        if constexpr (is_bounded_array_v<remove_reference_t<_Rg>>) return extent_v<remove_reference_t<_Rg>>;
        else if constexpr (__mem_size<_Rg>) return __r.size();
        else if constexpr (__own_size<_Rg>) return size(__r);
        else { const auto __n = __end()(__r) - __begin()(__r); return static_cast<make_unsigned_t<remove_const_t<decltype(__n)>>>(__n); }
    }
};
struct __ssize {
    template<class _Rg> requires requires(_Rg &__r) { __size()(__r); } constexpr auto operator()(_Rg &&__r) const { return static_cast<common_type_t<ptrdiff_t, make_signed_t<decltype(__size()(__r))>>>(__size()(__r)); }
};
template<class _Rg> concept __mem_empty = requires(_Rg &__r) { bool(__r.empty()); };
struct __empty {
    template<class _Rg> requires (__mem_empty<_Rg> || requires(_Rg &__r) { __size()(__r); } || forward_iterator<__begin_t<_Rg>>) constexpr bool operator()(_Rg &&__r) const
    {
        if constexpr (__mem_empty<_Rg>) return bool(__r.empty());
        else if constexpr (requires { __size()(__r); }) return __size()(__r) == 0;
        else return bool(__begin()(__r) == __end()(__r));
    }
};
template<class _Rg> concept __mem_data = requires(_Rg &__r) { requires is_pointer_v<decay_t<decltype(__r.data())>>; };
struct __data {
    template<class _Rg> requires (__keeps<_Rg> && (__mem_data<_Rg> || contiguous_iterator<__begin_t<_Rg>>)) constexpr auto operator()(_Rg &&__r) const
    {
        if constexpr (__mem_data<_Rg>) return __r.data(); else return std::to_address(__begin()(__r));
    }
};
template<class _Fn> struct __of_const {                        /* cbegin: begin of the same thing seen as const */
    template<class _Rg> requires requires(const remove_reference_t<_Rg> &__r) { _Fn()(__r); } && __keeps<_Rg> constexpr auto operator()(_Rg &&__r) const { return _Fn()(static_cast<const remove_reference_t<_Rg> &>(__r)); }
};
}
inline namespace __names {
inline constexpr __acc::__begin begin{};
inline constexpr __acc::__end end{};
inline constexpr __acc::__rbegin rbegin{};
inline constexpr __acc::__rend rend{};
inline constexpr __acc::__size size{};
inline constexpr __acc::__ssize ssize{};
inline constexpr __acc::__empty empty{};
inline constexpr __acc::__data data{};
inline constexpr __acc::__of_const<__acc::__begin> cbegin{};
inline constexpr __acc::__of_const<__acc::__end> cend{};
inline constexpr __acc::__of_const<__acc::__rbegin> crbegin{};
inline constexpr __acc::__of_const<__acc::__rend> crend{};
inline constexpr __acc::__of_const<__acc::__data> cdata{};
}

/* ------------------------------------------------------------------ the concepts */
template<class _Rg> concept range = requires(_Rg &__r) { ranges::begin(__r); ranges::end(__r); };
template<class _Rg> concept borrowed_range = range<_Rg> && __keeps<_Rg>;
template<class _Rg> using iterator_t = decltype(ranges::begin(std::declval<_Rg &>()));
template<range _Rg> using sentinel_t = decltype(ranges::end(std::declval<_Rg &>()));
template<range _Rg> using range_difference_t = iter_difference_t<iterator_t<_Rg>>;
template<range _Rg> using range_value_t = iter_value_t<iterator_t<_Rg>>;
template<range _Rg> using range_reference_t = iter_reference_t<iterator_t<_Rg>>;
template<range _Rg> using range_rvalue_reference_t = iter_rvalue_reference_t<iterator_t<_Rg>>;
template<range _Rg> using range_common_reference_t = iter_common_reference_t<iterator_t<_Rg>>;
template<class _Rg> concept sized_range = range<_Rg> && requires(_Rg &__r) { ranges::size(__r); };
template<sized_range _Rg> using range_size_t = decltype(ranges::size(std::declval<_Rg &>()));
template<class _Rg, class _Tp> concept output_range = range<_Rg> && output_iterator<iterator_t<_Rg>, _Tp>;
template<class _Rg> concept input_range = range<_Rg> && input_iterator<iterator_t<_Rg>>;
template<class _Rg> concept forward_range = input_range<_Rg> && forward_iterator<iterator_t<_Rg>>;
template<class _Rg> concept bidirectional_range = forward_range<_Rg> && bidirectional_iterator<iterator_t<_Rg>>;
template<class _Rg> concept random_access_range = bidirectional_range<_Rg> && random_access_iterator<iterator_t<_Rg>>;
template<class _Rg> concept contiguous_range = random_access_range<_Rg> && contiguous_iterator<iterator_t<_Rg>> && requires(_Rg &__r) { { ranges::data(__r) } -> same_as<add_pointer_t<range_reference_t<_Rg>>>; };
template<class _Rg> concept common_range = range<_Rg> && same_as<iterator_t<_Rg>, sentinel_t<_Rg>>;

struct view_base {};
template<class _Dp> requires is_class_v<_Dp> && same_as<_Dp, remove_cv_t<_Dp>> class view_interface;
template<class _Dp> void __is_interface(const view_interface<_Dp> *);
template<class _Rg> inline constexpr bool enable_view = derived_from<_Rg, view_base> || requires(_Rg *__r) { ranges::__is_interface(__r); };
template<class _Rg> concept view = range<_Rg> && movable<_Rg> && enable_view<_Rg>;
template<class _Tp> inline constexpr bool __is_init_list = false;
template<class _Tp> inline constexpr bool __is_init_list<initializer_list<_Tp>> = true;
template<class _Rg> concept viewable_range = range<_Rg> && ((view<remove_cvref_t<_Rg>> && constructible_from<remove_cvref_t<_Rg>, _Rg>)
    || (!view<remove_cvref_t<_Rg>> && (is_lvalue_reference_v<_Rg> || (movable<remove_reference_t<_Rg>> && !__is_init_list<remove_cvref_t<_Rg>>))));
template<class _Ch, class _Tr> inline constexpr bool enable_view<basic_string_view<_Ch, _Tr>> = true;
template<class _Ch, class _Tr> inline constexpr bool enable_borrowed_range<basic_string_view<_Ch, _Tr>> = true;
template<class _Tp, size_t _Np> inline constexpr bool enable_view<span<_Tp, _Np>> = true;
template<class _Tp, size_t _Np> inline constexpr bool enable_borrowed_range<span<_Tp, _Np>> = true;

/* ------------------------------------------------------------------ distance: here, as it takes ranges too */
struct __distance {
    template<class _It, sentinel_for<_It> _End> constexpr iter_difference_t<_It> operator()(_It __i, _End __e) const
    {
        if constexpr (sized_sentinel_for<_End, _It>) return __e - __i;
        else {
            iter_difference_t<_It> __n = 0;
            for (; __i != __e; ++__i) ++__n;
            return __n;
        }
    }
    template<range _Rg> constexpr range_difference_t<_Rg> operator()(_Rg &&__r) const
    {
        if constexpr (sized_range<_Rg>) return static_cast<range_difference_t<_Rg>>(ranges::size(__r));
        else return (*this)(ranges::begin(__r), ranges::end(__r));
    }
};
inline constexpr __distance distance{};

/* ------------------------------------------------------------------ what every view can do */
template<class _Dp> requires is_class_v<_Dp> && same_as<_Dp, remove_cv_t<_Dp>> class view_interface {
    constexpr _Dp &_M_me() noexcept { return static_cast<_Dp &>(*this); }
    constexpr const _Dp &_M_me() const noexcept { return static_cast<const _Dp &>(*this); }
public:
#define _CXX_VIEW_PART(__q) \
    [[nodiscard]] constexpr bool empty() __q requires (sized_range<__q _Dp> || forward_range<__q _Dp>) { if constexpr (sized_range<__q _Dp>) return ranges::size(_M_me()) == 0; else return ranges::begin(_M_me()) == ranges::end(_M_me()); } \
    constexpr explicit operator bool() __q requires requires(__q _Dp &__d) { ranges::empty(__d); } { return !ranges::empty(_M_me()); } \
    constexpr auto data() __q requires contiguous_iterator<iterator_t<__q _Dp>> { return std::to_address(ranges::begin(_M_me())); } \
    constexpr auto size() __q requires forward_range<__q _Dp> && sized_sentinel_for<sentinel_t<__q _Dp>, iterator_t<__q _Dp>> { const auto __n = ranges::end(_M_me()) - ranges::begin(_M_me()); return static_cast<make_unsigned_t<remove_const_t<decltype(__n)>>>(__n); } \
    constexpr decltype(auto) front() __q requires forward_range<__q _Dp> { return *ranges::begin(_M_me()); } \
    constexpr decltype(auto) back() __q requires bidirectional_range<__q _Dp> && common_range<__q _Dp> { return *ranges::prev(ranges::end(_M_me())); } \
    template<random_access_range _Rg = __q _Dp> constexpr decltype(auto) operator[](range_difference_t<_Rg> __n) __q { return ranges::begin(_M_me())[__n]; }
    _CXX_VIEW_PART()
    _CXX_VIEW_PART(const)
#undef _CXX_VIEW_PART
};

/* ------------------------------------------------------------------ an iterator and an end */
enum class subrange_kind : bool { unsized, sized };
template<class _From, class _To> concept __safely = convertible_to<_From, _To> && !(is_pointer_v<decay_t<_From>> && is_pointer_v<decay_t<_To>> && !convertible_to<remove_pointer_t<decay_t<_From>> (*)[], remove_pointer_t<decay_t<_To>> (*)[]>);
template<input_or_output_iterator _It, sentinel_for<_It> _End = _It, subrange_kind _Kd = sized_sentinel_for<_End, _It> ? subrange_kind::sized : subrange_kind::unsized>
requires (_Kd == subrange_kind::sized || !sized_sentinel_for<_End, _It>) class subrange : public view_interface<subrange<_It, _End, _Kd>> {
    static constexpr bool _S_store = _Kd == subrange_kind::sized && !sized_sentinel_for<_End, _It>;
    using _Size = make_unsigned_t<iter_difference_t<_It>>;
    _It _M_b = _It();
    _End _M_e = _End();
    conditional_t<_S_store, _Size, subrange_kind> _M_n{};
public:
    constexpr subrange() requires default_initializable<_It> = default;
    template<__safely<_It> _Up> requires (!_S_store) constexpr subrange(_Up __b, _End __e) : _M_b(std::move(__b)), _M_e(std::move(__e)) {}
    template<__safely<_It> _Up> requires (_Kd == subrange_kind::sized) constexpr subrange(_Up __b, _End __e, _Size __n) : _M_b(std::move(__b)), _M_e(std::move(__e)) { if constexpr (_S_store) _M_n = __n; else static_cast<void>(__n); }
    template<borrowed_range _Rg> requires (!is_same_v<remove_cvref_t<_Rg>, subrange> && __safely<iterator_t<_Rg>, _It> && convertible_to<sentinel_t<_Rg>, _End>)
    constexpr subrange(_Rg &&__r) : _M_b(ranges::begin(__r)), _M_e(ranges::end(__r)) { if constexpr (_S_store) _M_n = static_cast<_Size>(ranges::size(__r)); }
    template<borrowed_range _Rg> requires (__safely<iterator_t<_Rg>, _It> && convertible_to<sentinel_t<_Rg>, _End> && _Kd == subrange_kind::sized) constexpr subrange(_Rg &&__r, _Size __n) : subrange(ranges::begin(__r), ranges::end(__r), __n) {}
    template<class _Pt> requires (!is_reference_v<_Pt> && !range<_Pt> && requires { tuple_size<_Pt>::value; requires tuple_size<_Pt>::value == 2; } && constructible_from<_Pt, const _It &, const _End &>) constexpr operator _Pt() const { return _Pt(_M_b, _M_e); }
    constexpr _It begin() const requires copyable<_It> { return _M_b; }
    [[nodiscard]] constexpr _It begin() requires (!copyable<_It>) { return std::move(_M_b); }
    constexpr _End end() const { return _M_e; }
    [[nodiscard]] constexpr bool empty() const { return _M_b == _M_e; }
    constexpr _Size size() const requires (_Kd == subrange_kind::sized) { if constexpr (_S_store) return _M_n; else return static_cast<_Size>(_M_e - _M_b); }
    [[nodiscard]] constexpr subrange next(iter_difference_t<_It> __n = 1) const & requires forward_iterator<_It> { subrange __t = *this; __t.advance(__n); return __t; }
    [[nodiscard]] constexpr subrange next(iter_difference_t<_It> __n = 1) && { advance(__n); return std::move(*this); }
    [[nodiscard]] constexpr subrange prev(iter_difference_t<_It> __n = 1) const requires bidirectional_iterator<_It> { subrange __t = *this; __t.advance(-__n); return __t; }
    constexpr subrange &advance(iter_difference_t<_It> __n)
    {
        if constexpr (bidirectional_iterator<_It>) if (__n < 0) {
            ranges::advance(_M_b, __n);
            if constexpr (_S_store) _M_n += static_cast<_Size>(-__n);
            return *this;
        }
        const auto __d = __n - ranges::advance(_M_b, __n, _M_e);
        if constexpr (_S_store) _M_n -= static_cast<_Size>(__d); else static_cast<void>(__d);
        return *this;
    }
};
template<input_or_output_iterator _It, sentinel_for<_It> _End> subrange(_It, _End) -> subrange<_It, _End>;
template<input_or_output_iterator _It, sentinel_for<_It> _End> subrange(_It, _End, make_unsigned_t<iter_difference_t<_It>>) -> subrange<_It, _End, subrange_kind::sized>;
template<borrowed_range _Rg> subrange(_Rg &&) -> subrange<iterator_t<_Rg>, sentinel_t<_Rg>, sized_range<_Rg> || sized_sentinel_for<sentinel_t<_Rg>, iterator_t<_Rg>> ? subrange_kind::sized : subrange_kind::unsized>;
template<borrowed_range _Rg> subrange(_Rg &&, make_unsigned_t<range_difference_t<_Rg>>) -> subrange<iterator_t<_Rg>, sentinel_t<_Rg>, subrange_kind::sized>;
template<class _It, class _End, subrange_kind _Kd> inline constexpr bool enable_borrowed_range<subrange<_It, _End, _Kd>> = true;
template<size_t _Np, class _It, class _End, subrange_kind _Kd> requires (_Np < 2) constexpr auto get(const subrange<_It, _End, _Kd> &__r) { if constexpr (_Np == 0) return __r.begin(); else return __r.end(); }
template<size_t _Np, class _It, class _End, subrange_kind _Kd> requires (_Np < 2) constexpr auto get(subrange<_It, _End, _Kd> &&__r) { if constexpr (_Np == 0) return __r.begin(); else return __r.end(); }

/* stands for an iterator into a range that is already gone */
struct dangling {
    constexpr dangling() noexcept = default;
    template<class... _Args> constexpr dangling(_Args &&...) noexcept {}
};
template<range _Rg> using borrowed_iterator_t = conditional_t<borrowed_range<_Rg>, iterator_t<_Rg>, dangling>;
template<bool, class _Rg> struct __borrowed_sub { using type = dangling; };
template<class _Rg> struct __borrowed_sub<true, _Rg> { using type = subrange<iterator_t<_Rg>>; };
template<range _Rg> using borrowed_subrange_t = typename __borrowed_sub<borrowed_range<_Rg>, _Rg>::type;

#ifdef _CXX23
/* what iota and some others give back */
template<class _Ob, class _Tp> struct out_value_result {
    [[no_unique_address]] _Ob out;
    [[no_unique_address]] _Tp value;
    template<class _O2, class _T2> requires (convertible_to<const _Ob &, _O2> && convertible_to<const _Tp &, _T2>) constexpr operator out_value_result<_O2, _T2>() const & { return {out, value}; }
    template<class _O2, class _T2> requires (convertible_to<_Ob, _O2> && convertible_to<_Tp, _T2>) constexpr operator out_value_result<_O2, _T2>() && { return {std::move(out), std::move(value)}; }
};
#endif

}

using ranges::get;
template<class _It, class _End, ranges::subrange_kind _Kd> struct tuple_size<ranges::subrange<_It, _End, _Kd>> : integral_constant<size_t, 2> {};
template<class _It, class _End, ranges::subrange_kind _Kd> struct tuple_element<0, ranges::subrange<_It, _End, _Kd>> { using type = _It; };
template<class _It, class _End, ranges::subrange_kind _Kd> struct tuple_element<1, ranges::subrange<_It, _End, _Kd>> { using type = _End; };
template<class _It, class _End, ranges::subrange_kind _Kd> struct tuple_element<0, const ranges::subrange<_It, _End, _Kd>> { using type = _It; };
template<class _It, class _End, ranges::subrange_kind _Kd> struct tuple_element<1, const ranges::subrange<_It, _End, _Kd>> { using type = _End; };

}

#endif
#endif
