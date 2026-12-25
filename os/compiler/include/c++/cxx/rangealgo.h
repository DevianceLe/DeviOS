/* cxx/rangealgo.h -- the algorithms in namespace ranges: for whole ranges, for an end of another type, with a projection
 * (part of <algorithm>).  Each is an object with two operator(): the first takes iterators and works, the second takes
 * a range.  What goes over the elements more than once is done by the older algorithm of the same name. */
#ifndef _CXX_RANGEALGO_H
#define _CXX_RANGEALGO_H

#include <cxx/config.h>
#ifdef _CXX_CONCEPTS
#include <cxx/rangebase.h>
#include <cxx/refwrap.h>
#ifdef _CXX23
#include <optional>
#endif

namespace std {
namespace ranges {

/* ------------------------------------------------------------------ what they give back */
#define _CXX_CONV(...) requires (__VA_ARGS__)
template<class _Ia, class _Ob> struct in_fun_result {
    [[no_unique_address]] _Ia in;
    [[no_unique_address]] _Ob fun;
    template<class _I2, class _O2> _CXX_CONV(convertible_to<const _Ia &, _I2> && convertible_to<const _Ob &, _O2>) constexpr operator in_fun_result<_I2, _O2>() const & { return {in, fun}; }
    template<class _I2, class _O2> _CXX_CONV(convertible_to<_Ia, _I2> && convertible_to<_Ob, _O2>) constexpr operator in_fun_result<_I2, _O2>() && { return {std::move(in), std::move(fun)}; }
};
template<class _Ia, class _Ib> struct in_in_result {
    [[no_unique_address]] _Ia in1;
    [[no_unique_address]] _Ib in2;
    template<class _I2, class _O2> _CXX_CONV(convertible_to<const _Ia &, _I2> && convertible_to<const _Ib &, _O2>) constexpr operator in_in_result<_I2, _O2>() const & { return {in1, in2}; }
    template<class _I2, class _O2> _CXX_CONV(convertible_to<_Ia, _I2> && convertible_to<_Ib, _O2>) constexpr operator in_in_result<_I2, _O2>() && { return {std::move(in1), std::move(in2)}; }
};
template<class _Ia, class _Ob> struct in_out_result {
    [[no_unique_address]] _Ia in;
    [[no_unique_address]] _Ob out;
    template<class _I2, class _O2> _CXX_CONV(convertible_to<const _Ia &, _I2> && convertible_to<const _Ob &, _O2>) constexpr operator in_out_result<_I2, _O2>() const & { return {in, out}; }
    template<class _I2, class _O2> _CXX_CONV(convertible_to<_Ia, _I2> && convertible_to<_Ob, _O2>) constexpr operator in_out_result<_I2, _O2>() && { return {std::move(in), std::move(out)}; }
};
template<class _Ia, class _Ib, class _Ob> struct in_in_out_result {
    [[no_unique_address]] _Ia in1;
    [[no_unique_address]] _Ib in2;
    [[no_unique_address]] _Ob out;
    template<class _I2, class _I3, class _O2> _CXX_CONV(convertible_to<const _Ia &, _I2> && convertible_to<const _Ib &, _I3> && convertible_to<const _Ob &, _O2>) constexpr operator in_in_out_result<_I2, _I3, _O2>() const & { return {in1, in2, out}; }
    template<class _I2, class _I3, class _O2> _CXX_CONV(convertible_to<_Ia, _I2> && convertible_to<_Ib, _I3> && convertible_to<_Ob, _O2>) constexpr operator in_in_out_result<_I2, _I3, _O2>() && { return {std::move(in1), std::move(in2), std::move(out)}; }
};
template<class _Ia, class _Oa, class _Ob> struct in_out_out_result {
    [[no_unique_address]] _Ia in;
    [[no_unique_address]] _Oa out1;
    [[no_unique_address]] _Ob out2;
    template<class _I2, class _O2, class _O3> _CXX_CONV(convertible_to<const _Ia &, _I2> && convertible_to<const _Oa &, _O2> && convertible_to<const _Ob &, _O3>) constexpr operator in_out_out_result<_I2, _O2, _O3>() const & { return {in, out1, out2}; }
    template<class _I2, class _O2, class _O3> _CXX_CONV(convertible_to<_Ia, _I2> && convertible_to<_Oa, _O2> && convertible_to<_Ob, _O3>) constexpr operator in_out_out_result<_I2, _O2, _O3>() && { return {std::move(in), std::move(out1), std::move(out2)}; }
};
template<class _Tp> struct min_max_result {
    [[no_unique_address]] _Tp min;
    [[no_unique_address]] _Tp max;
    template<class _T2> _CXX_CONV(convertible_to<const _Tp &, _T2>) constexpr operator min_max_result<_T2>() const & { return {min, max}; }
    template<class _T2> _CXX_CONV(convertible_to<_Tp, _T2>) constexpr operator min_max_result<_T2>() && { return {std::move(min), std::move(max)}; }
};
template<class _It> struct in_found_result {
    [[no_unique_address]] _It in;
    bool found;
    template<class _I2> _CXX_CONV(convertible_to<const _It &, _I2>) constexpr operator in_found_result<_I2>() const & { return {in, found}; }
    template<class _I2> _CXX_CONV(convertible_to<_It, _I2>) constexpr operator in_found_result<_I2>() && { return {std::move(in), found}; }
};
template<class _It, class _Tp> struct in_value_result {
    [[no_unique_address]] _It in;
    [[no_unique_address]] _Tp value;
    template<class _I2, class _T2> _CXX_CONV(convertible_to<const _It &, _I2> && convertible_to<const _Tp &, _T2>) constexpr operator in_value_result<_I2, _T2>() const & { return {in, value}; }
    template<class _I2, class _T2> _CXX_CONV(convertible_to<_It, _I2> && convertible_to<_Tp, _T2>) constexpr operator in_value_result<_I2, _T2>() && { return {std::move(in), std::move(value)}; }
};
#undef _CXX_CONV

/* a comparison and a projection as one comparison; the value a search is for is not projected */
template<class _Cmp, class _Pj> struct __by {
    _Cmp &__c;
    _Pj &__p;
    template<class _Ta, class _Tb> constexpr bool operator()(_Ta &&__a, _Tb &&__b) const { return bool(std::__invoke(__c, std::__invoke(__p, static_cast<_Ta &&>(__a)), std::__invoke(__p, static_cast<_Tb &&>(__b)))); }
};
template<class _Cmp, class _Pj> __by(_Cmp &, _Pj &) -> __by<_Cmp, _Pj>;
template<class _Cmp, class _Pa, class _Pb> struct __by2 {
    _Cmp &__c;
    _Pa &__p;
    _Pb &__q;
    template<class _Ta, class _Tb> constexpr bool operator()(_Ta &&__a, _Tb &&__b) const { return bool(std::__invoke(__c, std::__invoke(__p, static_cast<_Ta &&>(__a)), std::__invoke(__q, static_cast<_Tb &&>(__b)))); }
};
template<class _Cmp, class _Pa, class _Pb> __by2(_Cmp &, _Pa &, _Pb &) -> __by2<_Cmp, _Pa, _Pb>;
template<class _Pr, class _Pj> struct __if {
    _Pr &__c;
    _Pj &__p;
    template<class _Tp> constexpr bool operator()(_Tp &&__v) const { return bool(std::__invoke(__c, std::__invoke(__p, static_cast<_Tp &&>(__v)))); }
};
template<class _Pr, class _Pj> __if(_Pr &, _Pj &) -> __if<_Pr, _Pj>;

/* An array is a range and turns into an iterator too: sort(a, a + n) must not be taken for a range and a comparison.
 * So for an array it is checked that what should be called can be called. */
template<class _Rg, class _Pj> concept __p0 = !__arr<_Rg> || invocable<_Pj &, range_reference_t<_Rg>>;
template<class _Rg, class _Pj, class _Fn, class... _More> concept __p1 = !__arr<_Rg> || (invocable<_Pj &, range_reference_t<_Rg>> && requires { typename invoke_result_t<_Fn &, invoke_result_t<_Pj &, range_reference_t<_Rg>>, _More...>; });
template<class _Rg, class _Pj, class _Fn> concept __p2 = !__arr<_Rg> || (invocable<_Pj &, range_reference_t<_Rg>> && requires { typename invoke_result_t<_Fn &, invoke_result_t<_Pj &, range_reference_t<_Rg>>, invoke_result_t<_Pj &, range_reference_t<_Rg>>>; });

/* the heads that nearly all have */
#define _CXX_IT(__it, __end) input_iterator __it, sentinel_for<__it> __end
#define _CXX_FW(__it, __end) forward_iterator __it, sentinel_for<__it> __end
#define _CXX_BI(__it, __end) bidirectional_iterator __it, sentinel_for<__it> __end
#define _CXX_RA(__it, __end) random_access_iterator __it, sentinel_for<__it> __end
#define _CXX_BE(__r) ranges::begin(__r), ranges::end(__r)
#define _CXX_ALGO(__name) inline constexpr __##__name##_fn __name{};

/* ------------------------------------------------------------------ looking */
#define _CXX_ANY_ALL(__name, __stop, __result) \
struct __##__name##_fn { \
    template<_CXX_IT(_It, _End), class _Pr, class _Pj = identity> constexpr bool operator()(_It __i, _End __e, _Pr __f, _Pj __p = {}) const { for (; __i != __e; ++__i) if (__stop bool(std::__invoke(__f, std::__invoke(__p, *__i)))) return __result; return !__result; } \
    template<input_range _Rg, class _Pr, class _Pj = identity> requires __p1<_Rg, _Pj, _Pr> constexpr bool operator()(_Rg &&__r, _Pr __f, _Pj __p = {}) const { return (*this)(_CXX_BE(__r), std::move(__f), std::move(__p)); } \
}; \
_CXX_ALGO(__name)
_CXX_ANY_ALL(all_of, !, false)
_CXX_ANY_ALL(any_of, , true)
_CXX_ANY_ALL(none_of, , false)
#undef _CXX_ANY_ALL
template<class _It, class _Fn> using for_each_result = in_fun_result<_It, _Fn>;
struct __for_each_fn {
    template<_CXX_IT(_It, _End), class _Fn, class _Pj = identity> constexpr for_each_result<_It, _Fn> operator()(_It __i, _End __e, _Fn __f, _Pj __p = {}) const { for (; __i != __e; ++__i) std::__invoke(__f, std::__invoke(__p, *__i)); return {std::move(__i), std::move(__f)}; }
    template<input_range _Rg, class _Fn, class _Pj = identity> requires __p1<_Rg, _Pj, _Fn> constexpr for_each_result<borrowed_iterator_t<_Rg>, _Fn> operator()(_Rg &&__r, _Fn __f, _Pj __p = {}) const { return (*this)(_CXX_BE(__r), std::move(__f), std::move(__p)); }
};
_CXX_ALGO(for_each)
template<class _It, class _Fn> using for_each_n_result = in_fun_result<_It, _Fn>;
struct __for_each_n_fn {
    template<input_iterator _It, class _Fn, class _Pj = identity> constexpr for_each_n_result<_It, _Fn> operator()(_It __i, iter_difference_t<_It> __n, _Fn __f, _Pj __p = {}) const { for (; __n > 0; --__n, (void)++__i) std::__invoke(__f, std::__invoke(__p, *__i)); return {std::move(__i), std::move(__f)}; }
};
_CXX_ALGO(for_each_n)
struct __find_fn {
    template<_CXX_IT(_It, _End), class _Tp, class _Pj = identity> constexpr _It operator()(_It __i, _End __e, const _Tp &__v, _Pj __p = {}) const { for (; __i != __e; ++__i) if (std::__invoke(__p, *__i) == __v) break; return __i; }
    template<input_range _Rg, class _Tp, class _Pj = identity> requires __p0<_Rg, _Pj> constexpr borrowed_iterator_t<_Rg> operator()(_Rg &&__r, const _Tp &__v, _Pj __p = {}) const { return (*this)(_CXX_BE(__r), __v, std::move(__p)); }
};
_CXX_ALGO(find)
#define _CXX_FIND_IF(__name, __not) \
struct __##__name##_fn { \
    template<_CXX_IT(_It, _End), class _Pr, class _Pj = identity> constexpr _It operator()(_It __i, _End __e, _Pr __f, _Pj __p = {}) const { for (; __i != __e; ++__i) if (__not bool(std::__invoke(__f, std::__invoke(__p, *__i)))) break; return __i; } \
    template<input_range _Rg, class _Pr, class _Pj = identity> requires __p1<_Rg, _Pj, _Pr> constexpr borrowed_iterator_t<_Rg> operator()(_Rg &&__r, _Pr __f, _Pj __p = {}) const { return (*this)(_CXX_BE(__r), std::move(__f), std::move(__p)); } \
}; \
_CXX_ALGO(__name)
_CXX_FIND_IF(find_if, )
_CXX_FIND_IF(find_if_not, !)
#undef _CXX_FIND_IF
struct __count_fn {
    template<_CXX_IT(_It, _End), class _Tp, class _Pj = identity> constexpr iter_difference_t<_It> operator()(_It __i, _End __e, const _Tp &__v, _Pj __p = {}) const { iter_difference_t<_It> __n = 0; for (; __i != __e; ++__i) if (std::__invoke(__p, *__i) == __v) ++__n; return __n; }
    template<input_range _Rg, class _Tp, class _Pj = identity> requires __p0<_Rg, _Pj> constexpr range_difference_t<_Rg> operator()(_Rg &&__r, const _Tp &__v, _Pj __p = {}) const { return (*this)(_CXX_BE(__r), __v, std::move(__p)); }
};
_CXX_ALGO(count)
struct __count_if_fn {
    template<_CXX_IT(_It, _End), class _Pr, class _Pj = identity> constexpr iter_difference_t<_It> operator()(_It __i, _End __e, _Pr __f, _Pj __p = {}) const { iter_difference_t<_It> __n = 0; for (; __i != __e; ++__i) if (std::__invoke(__f, std::__invoke(__p, *__i))) ++__n; return __n; }
    template<input_range _Rg, class _Pr, class _Pj = identity> requires __p1<_Rg, _Pj, _Pr> constexpr range_difference_t<_Rg> operator()(_Rg &&__r, _Pr __f, _Pj __p = {}) const { return (*this)(_CXX_BE(__r), std::move(__f), std::move(__p)); }
};
_CXX_ALGO(count_if)
template<class _Ia, class _Ib> using mismatch_result = in_in_result<_Ia, _Ib>;
struct __mismatch_fn {
    template<_CXX_IT(_Ia, _Ea), _CXX_IT(_Ib, _Eb), class _Pr = ranges::equal_to, class _Pa = identity, class _Pb = identity> constexpr mismatch_result<_Ia, _Ib> operator()(_Ia __a, _Ea __ea, _Ib __b, _Eb __eb, _Pr __f = {}, _Pa __p = {}, _Pb __q = {}) const
    {
        for (; __a != __ea && __b != __eb && bool(std::__invoke(__f, std::__invoke(__p, *__a), std::__invoke(__q, *__b))); ++__a, (void)++__b) {}
        return {std::move(__a), std::move(__b)};
    }
    template<input_range _Ra, input_range _Rb, class _Pr = ranges::equal_to, class _Pa = identity, class _Pb = identity> constexpr mismatch_result<borrowed_iterator_t<_Ra>, borrowed_iterator_t<_Rb>> operator()(_Ra &&__a, _Rb &&__b, _Pr __f = {}, _Pa __p = {}, _Pb __q = {}) const
    { return (*this)(_CXX_BE(__a), _CXX_BE(__b), std::move(__f), std::move(__p), std::move(__q)); }
};
_CXX_ALGO(mismatch)
struct __equal_fn {
    template<_CXX_IT(_Ia, _Ea), _CXX_IT(_Ib, _Eb), class _Pr = ranges::equal_to, class _Pa = identity, class _Pb = identity> constexpr bool operator()(_Ia __a, _Ea __ea, _Ib __b, _Eb __eb, _Pr __f = {}, _Pa __p = {}, _Pb __q = {}) const
    {
        if constexpr (sized_sentinel_for<_Ea, _Ia> && sized_sentinel_for<_Eb, _Ib>) if (__ea - __a != __eb - __b) return false;
        for (; __a != __ea; ++__a, (void)++__b) if (__b == __eb || !bool(std::__invoke(__f, std::__invoke(__p, *__a), std::__invoke(__q, *__b)))) return false;
        return __b == __eb;
    }
    template<input_range _Ra, input_range _Rb, class _Pr = ranges::equal_to, class _Pa = identity, class _Pb = identity> constexpr bool operator()(_Ra &&__a, _Rb &&__b, _Pr __f = {}, _Pa __p = {}, _Pb __q = {}) const
    {
        if constexpr (sized_range<_Ra> && sized_range<_Rb>) if (ranges::distance(__a) != ranges::distance(__b)) return false;
        return (*this)(_CXX_BE(__a), _CXX_BE(__b), std::move(__f), std::move(__p), std::move(__q));
    }
};
_CXX_ALGO(equal)
struct __lexicographical_compare_fn {
    template<_CXX_IT(_Ia, _Ea), _CXX_IT(_Ib, _Eb), class _Pa = identity, class _Pb = identity, class _Cmp = ranges::less> constexpr bool operator()(_Ia __a, _Ea __ea, _Ib __b, _Eb __eb, _Cmp __c = {}, _Pa __p = {}, _Pb __q = {}) const
    {
        for (; __a != __ea && __b != __eb; ++__a, (void)++__b) {
            if (std::__invoke(__c, std::__invoke(__p, *__a), std::__invoke(__q, *__b))) return true;
            if (std::__invoke(__c, std::__invoke(__q, *__b), std::__invoke(__p, *__a))) return false;
        }
        return __a == __ea && __b != __eb;
    }
    template<input_range _Ra, input_range _Rb, class _Pa = identity, class _Pb = identity, class _Cmp = ranges::less> constexpr bool operator()(_Ra &&__a, _Rb &&__b, _Cmp __c = {}, _Pa __p = {}, _Pb __q = {}) const
    { return (*this)(_CXX_BE(__a), _CXX_BE(__b), std::move(__c), std::move(__p), std::move(__q)); }
};
_CXX_ALGO(lexicographical_compare)
struct __find_first_of_fn {
    template<_CXX_IT(_Ia, _Ea), _CXX_FW(_Ib, _Eb), class _Pr = ranges::equal_to, class _Pa = identity, class _Pb = identity> constexpr _Ia operator()(_Ia __a, _Ea __ea, _Ib __b, _Eb __eb, _Pr __f = {}, _Pa __p = {}, _Pb __q = {}) const
    { for (; __a != __ea; ++__a) for (_Ib __j = __b; __j != __eb; ++__j) if (std::__invoke(__f, std::__invoke(__p, *__a), std::__invoke(__q, *__j))) return __a; return __a; }
    template<input_range _Ra, forward_range _Rb, class _Pr = ranges::equal_to, class _Pa = identity, class _Pb = identity> constexpr borrowed_iterator_t<_Ra> operator()(_Ra &&__a, _Rb &&__b, _Pr __f = {}, _Pa __p = {}, _Pb __q = {}) const
    { return (*this)(_CXX_BE(__a), _CXX_BE(__b), std::move(__f), std::move(__p), std::move(__q)); }
};
_CXX_ALGO(find_first_of)

/* these go over the elements more than once: they first look where the end is */
#define _CXX_ONE(__name, __iter, __range, __check, __fndef, __give, ...) \
struct __##__name##_fn { \
    template<__iter(_It, _End), class _Fn __fndef, class _Pj = identity> constexpr auto operator()(_It __i, _End __e, _Fn __f __VA_ARGS__, _Pj __p = {}) const { [[maybe_unused]] const _It __l = ranges::next(__i, __e); __give; } \
    template<__range _Rg, class _Fn __fndef, class _Pj = identity> requires __check<_Rg, _Pj, _Fn> constexpr auto operator()(_Rg &&__r, _Fn __f __VA_ARGS__, _Pj __p = {}) const { return ranges::__back<_Rg>((*this)(_CXX_BE(__r), std::move(__f), std::move(__p))); } \
}; \
_CXX_ALGO(__name)
template<class _Rg, class _Tp> constexpr auto __back(_Tp &&__v)     /* a range that is gone has no iterators to give back */
{
    if constexpr (borrowed_range<_Rg> || is_arithmetic_v<remove_cvref_t<_Tp>>) return static_cast<_Tp &&>(__v); else return dangling();
}
_CXX_ONE(adjacent_find, _CXX_FW, forward_range, __p2, = ranges::equal_to, return std::adjacent_find(__i, __l, __by{__f, __p}), = {})
_CXX_ONE(is_sorted, _CXX_FW, forward_range, __p2, = ranges::less, return std::is_sorted(__i, __l, __by{__f, __p}), = {})
_CXX_ONE(is_sorted_until, _CXX_FW, forward_range, __p2, = ranges::less, return std::is_sorted_until(__i, __l, __by{__f, __p}), = {})
_CXX_ONE(sort, _CXX_RA, random_access_range, __p2, = ranges::less, std::sort(__i, __l, __by{__f, __p}); return __l, = {})
_CXX_ONE(stable_sort, _CXX_RA, random_access_range, __p2, = ranges::less, std::stable_sort(__i, __l, __by{__f, __p}); return __l, = {})
_CXX_ONE(push_heap, _CXX_RA, random_access_range, __p2, = ranges::less, std::push_heap(__i, __l, __by{__f, __p}); return __l, = {})
_CXX_ONE(pop_heap, _CXX_RA, random_access_range, __p2, = ranges::less, std::pop_heap(__i, __l, __by{__f, __p}); return __l, = {})
_CXX_ONE(make_heap, _CXX_RA, random_access_range, __p2, = ranges::less, std::make_heap(__i, __l, __by{__f, __p}); return __l, = {})
_CXX_ONE(sort_heap, _CXX_RA, random_access_range, __p2, = ranges::less, std::sort_heap(__i, __l, __by{__f, __p}); return __l, = {})
_CXX_ONE(is_heap, _CXX_RA, random_access_range, __p2, = ranges::less, return std::is_heap(__i, __l, __by{__f, __p}), = {})
_CXX_ONE(is_heap_until, _CXX_RA, random_access_range, __p2, = ranges::less, return std::is_heap_until(__i, __l, __by{__f, __p}), = {})
_CXX_ONE(min_element, _CXX_FW, forward_range, __p2, = ranges::less, return std::min_element(__i, __l, __by{__f, __p}), = {})
_CXX_ONE(max_element, _CXX_FW, forward_range, __p2, = ranges::less, return std::max_element(__i, __l, __by{__f, __p}), = {})
_CXX_ONE(partition_point, _CXX_FW, forward_range, __p1, , return std::partition_point(__i, __l, __if{__f, __p}))
_CXX_ONE(remove_if, _CXX_FW, forward_range, __p1, , return subrange<_It>(std::remove_if(__i, __l, __if{__f, __p}), __l))
_CXX_ONE(partition, _CXX_FW, forward_range, __p1, , return subrange<_It>(std::partition(__i, __l, __if{__f, __p}), __l))
_CXX_ONE(stable_partition, _CXX_BI, bidirectional_range, __p1, , return subrange<_It>(std::stable_partition(__i, __l, __if{__f, __p}), __l))
_CXX_ONE(unique, _CXX_FW, forward_range, __p2, = ranges::equal_to, return subrange<_It>(std::unique(__i, __l, __by{__f, __p}), __l), = {})
#undef _CXX_ONE
struct __is_partitioned_fn {
    template<_CXX_IT(_It, _End), class _Pr, class _Pj = identity> constexpr bool operator()(_It __i, _End __e, _Pr __f, _Pj __p = {}) const
    { for (; __i != __e && bool(std::__invoke(__f, std::__invoke(__p, *__i))); ++__i) {} for (; __i != __e; ++__i) if (std::__invoke(__f, std::__invoke(__p, *__i))) return false; return true; }
    template<input_range _Rg, class _Pr, class _Pj = identity> requires __p1<_Rg, _Pj, _Pr> constexpr bool operator()(_Rg &&__r, _Pr __f, _Pj __p = {}) const { return (*this)(_CXX_BE(__r), std::move(__f), std::move(__p)); }
};
_CXX_ALGO(is_partitioned)
template<class _It> using minmax_element_result = min_max_result<_It>;
struct __minmax_element_fn {
    template<_CXX_FW(_It, _End), class _Cmp = ranges::less, class _Pj = identity> constexpr minmax_element_result<_It> operator()(_It __i, _End __e, _Cmp __c = {}, _Pj __p = {}) const { const auto __m = std::minmax_element(__i, ranges::next(__i, __e), __by{__c, __p}); return {__m.first, __m.second}; }
    template<forward_range _Rg, class _Cmp = ranges::less, class _Pj = identity> requires __p2<_Rg, _Pj, _Cmp> constexpr minmax_element_result<borrowed_iterator_t<_Rg>> operator()(_Rg &&__r, _Cmp __c = {}, _Pj __p = {}) const { return (*this)(_CXX_BE(__r), std::move(__c), std::move(__p)); }
};
_CXX_ALGO(minmax_element)

/* with a value: the comparison gets the projected element and the value as it is */
#define _CXX_VALUE(__name, __give) \
struct __##__name##_fn { \
    template<_CXX_FW(_It, _End), class _Tp, class _Pj = identity, class _Cmp = ranges::less> constexpr auto operator()(_It __i, _End __e, const _Tp &__v, _Cmp __c = {}, _Pj __p = {}) const \
    { [[maybe_unused]] identity __id; const _It __l = ranges::next(__i, __e); __give; } \
    template<forward_range _Rg, class _Tp, class _Pj = identity, class _Cmp = ranges::less> requires __p1<_Rg, _Pj, _Cmp, const _Tp &> constexpr auto operator()(_Rg &&__r, const _Tp &__v, _Cmp __c = {}, _Pj __p = {}) const { return ranges::__back<_Rg>((*this)(_CXX_BE(__r), __v, std::move(__c), std::move(__p))); } \
}; \
_CXX_ALGO(__name)
_CXX_VALUE(lower_bound, return std::lower_bound(__i, __l, __v, __by2{__c, __p, __id}))
_CXX_VALUE(upper_bound, return std::upper_bound(__i, __l, __v, __by2{__c, __id, __p}))
_CXX_VALUE(binary_search, const _It __k = std::lower_bound(__i, __l, __v, __by2{__c, __p, __id}); return __k != __l && !bool(std::__invoke(__c, __v, std::__invoke(__p, *__k))))
_CXX_VALUE(equal_range, const _It __k = std::lower_bound(__i, __l, __v, __by2{__c, __p, __id}); return subrange<_It>(__k, std::upper_bound(__k, __l, __v, __by2{__c, __id, __p})))
#undef _CXX_VALUE

struct __search_fn {
    template<_CXX_FW(_Ia, _Ea), _CXX_FW(_Ib, _Eb), class _Pr = ranges::equal_to, class _Pa = identity, class _Pb = identity> constexpr subrange<_Ia> operator()(_Ia __a, _Ea __ea, _Ib __b, _Eb __eb, _Pr __f = {}, _Pa __p = {}, _Pb __q = {}) const
    {
        for (;; ++__a) {
            _Ia __i = __a;
            for (_Ib __j = __b;; ++__i, (void)++__j) {
                if (__j == __eb) return {__a, __i};
                if (__i == __ea) return {__i, __i};
                if (!bool(std::__invoke(__f, std::__invoke(__p, *__i), std::__invoke(__q, *__j)))) break;
            }
        }
    }
    template<forward_range _Ra, forward_range _Rb, class _Pr = ranges::equal_to, class _Pa = identity, class _Pb = identity> constexpr borrowed_subrange_t<_Ra> operator()(_Ra &&__a, _Rb &&__b, _Pr __f = {}, _Pa __p = {}, _Pb __q = {}) const
    { return (*this)(_CXX_BE(__a), _CXX_BE(__b), std::move(__f), std::move(__p), std::move(__q)); }
};
_CXX_ALGO(search)
struct __search_n_fn {
    template<_CXX_FW(_It, _End), class _Tp, class _Pr = ranges::equal_to, class _Pj = identity> constexpr subrange<_It> operator()(_It __i, _End __e, iter_difference_t<_It> __n, const _Tp &__v, _Pr __f = {}, _Pj __p = {}) const
    {
        if (__n <= 0) return {__i, __i};
        for (; __i != __e; ++__i) {
            _It __k = __i;
            for (iter_difference_t<_It> __m = 0; __k != __e && bool(std::__invoke(__f, std::__invoke(__p, *__k), __v)); ) { ++__k; if (++__m == __n) return {__i, __k}; }
            __i = __k;
            if (__i == __e) break;
        }
        return {__i, __i};
    }
    template<forward_range _Rg, class _Tp, class _Pr = ranges::equal_to, class _Pj = identity> requires __p1<_Rg, _Pj, _Pr, const _Tp &> constexpr borrowed_subrange_t<_Rg> operator()(_Rg &&__r, range_difference_t<_Rg> __n, const _Tp &__v, _Pr __f = {}, _Pj __p = {}) const { return (*this)(_CXX_BE(__r), __n, __v, std::move(__f), std::move(__p)); }
};
_CXX_ALGO(search_n)
struct __find_end_fn {
    template<_CXX_FW(_Ia, _Ea), _CXX_FW(_Ib, _Eb), class _Pr = ranges::equal_to, class _Pa = identity, class _Pb = identity> constexpr subrange<_Ia> operator()(_Ia __a, _Ea __ea, _Ib __b, _Eb __eb, _Pr __f = {}, _Pa __p = {}, _Pb __q = {}) const
    {
        const _Ia __l = ranges::next(__a, __ea);
        subrange<_Ia> __found(__l, __l);
        if (__b == __eb) return __found;
        for (; __a != __l; ++__a) { auto __s = ranges::search(__a, __l, __b, __eb, __by2{__f, __p, __q}); if (__s.empty()) break; __found = __s; __a = __s.begin(); }
        return __found;
    }
    template<forward_range _Ra, forward_range _Rb, class _Pr = ranges::equal_to, class _Pa = identity, class _Pb = identity> constexpr borrowed_subrange_t<_Ra> operator()(_Ra &&__a, _Rb &&__b, _Pr __f = {}, _Pa __p = {}, _Pb __q = {}) const
    { return (*this)(_CXX_BE(__a), _CXX_BE(__b), std::move(__f), std::move(__p), std::move(__q)); }
};
_CXX_ALGO(find_end)
struct __is_permutation_fn {
    template<_CXX_FW(_Ia, _Ea), _CXX_FW(_Ib, _Eb), class _Pr = ranges::equal_to, class _Pa = identity, class _Pb = identity> constexpr bool operator()(_Ia __a, _Ea __ea, _Ib __b, _Eb __eb, _Pr __f = {}, _Pa __p = {}, _Pb __q = {}) const
    {
        if (ranges::distance(__a, __ea) != ranges::distance(__b, __eb)) return false;
        for (_Ia __i = __a; __i != __ea; ++__i) {           /* as many of each here as there */
            const auto __same = [&](auto &&__x) { return bool(std::__invoke(__f, std::__invoke(__p, *__i), __x)); };
            bool __seen = false;
            for (_Ia __k = __a; __k != __i; ++__k) if (__same(std::__invoke(__p, *__k))) { __seen = true; break; }
            if (!__seen && ranges::count_if(__i, __ea, __same, std::ref(__p)) != ranges::count_if(__b, __eb, __same, std::ref(__q))) return false;
        }
        return true;
    }
    template<forward_range _Ra, forward_range _Rb, class _Pr = ranges::equal_to, class _Pa = identity, class _Pb = identity> constexpr bool operator()(_Ra &&__a, _Rb &&__b, _Pr __f = {}, _Pa __p = {}, _Pb __q = {}) const
    { return (*this)(_CXX_BE(__a), _CXX_BE(__b), std::move(__f), std::move(__p), std::move(__q)); }
};
_CXX_ALGO(is_permutation)

/* ------------------------------------------------------------------ copying */
template<class _It, class _Out> using copy_result = in_out_result<_It, _Out>;
struct __copy_fn {
    template<_CXX_IT(_It, _End), weakly_incrementable _Out> constexpr copy_result<_It, _Out> operator()(_It __i, _End __e, _Out __o) const
    {
        if constexpr (same_as<_It, _End> && random_access_iterator<_It>) { __o = std::copy(__i, __e, std::move(__o)); return {std::move(__e), std::move(__o)}; }
        else { for (; __i != __e; ++__i, (void)++__o) *__o = *__i; return {std::move(__i), std::move(__o)}; }
    }
    template<input_range _Rg, weakly_incrementable _Out> constexpr copy_result<borrowed_iterator_t<_Rg>, _Out> operator()(_Rg &&__r, _Out __o) const { return (*this)(_CXX_BE(__r), std::move(__o)); }
};
_CXX_ALGO(copy)
template<class _It, class _Out> using copy_n_result = in_out_result<_It, _Out>;
struct __copy_n_fn { template<input_iterator _It, weakly_incrementable _Out> constexpr copy_n_result<_It, _Out> operator()(_It __i, iter_difference_t<_It> __n, _Out __o) const { for (; __n > 0; --__n, (void)++__i, (void)++__o) *__o = *__i; return {std::move(__i), std::move(__o)}; } };
_CXX_ALGO(copy_n)
template<class _It, class _Out> using copy_if_result = in_out_result<_It, _Out>;
struct __copy_if_fn {
    template<_CXX_IT(_It, _End), weakly_incrementable _Out, class _Pr, class _Pj = identity> constexpr copy_if_result<_It, _Out> operator()(_It __i, _End __e, _Out __o, _Pr __f, _Pj __p = {}) const { for (; __i != __e; ++__i) if (std::__invoke(__f, std::__invoke(__p, *__i))) { *__o = *__i; ++__o; } return {std::move(__i), std::move(__o)}; }
    template<input_range _Rg, weakly_incrementable _Out, class _Pr, class _Pj = identity> requires __p1<_Rg, _Pj, _Pr> constexpr copy_if_result<borrowed_iterator_t<_Rg>, _Out> operator()(_Rg &&__r, _Out __o, _Pr __f, _Pj __p = {}) const { return (*this)(_CXX_BE(__r), std::move(__o), std::move(__f), std::move(__p)); }
};
_CXX_ALGO(copy_if)
template<class _It, class _Out> using move_result = in_out_result<_It, _Out>;
struct __move_fn {
    template<_CXX_IT(_It, _End), weakly_incrementable _Out> constexpr move_result<_It, _Out> operator()(_It __i, _End __e, _Out __o) const { for (; __i != __e; ++__i, (void)++__o) *__o = ranges::iter_move(__i); return {std::move(__i), std::move(__o)}; }
    template<input_range _Rg, weakly_incrementable _Out> constexpr move_result<borrowed_iterator_t<_Rg>, _Out> operator()(_Rg &&__r, _Out __o) const { return (*this)(_CXX_BE(__r), std::move(__o)); }
};
_CXX_ALGO(move)
#define _CXX_BACKWARD(__name, __value) \
template<class _It, class _Out> using __name##_result = in_out_result<_It, _Out>; \
struct __##__name##_fn { \
    template<_CXX_BI(_It, _End), bidirectional_iterator _Out> constexpr __name##_result<_It, _Out> operator()(_It __b, _End __e, _Out __o) const { const _It __l = ranges::next(__b, __e); for (_It __i = __l; __i != __b; ) { --__i; --__o; *__o = __value; } return {std::move(__l), std::move(__o)}; } \
    template<bidirectional_range _Rg, bidirectional_iterator _Out> constexpr __name##_result<borrowed_iterator_t<_Rg>, _Out> operator()(_Rg &&__r, _Out __o) const { return (*this)(_CXX_BE(__r), std::move(__o)); } \
}; \
_CXX_ALGO(__name)
_CXX_BACKWARD(copy_backward, *__i)
_CXX_BACKWARD(move_backward, ranges::iter_move(__i))
#undef _CXX_BACKWARD
template<class _Ia, class _Ib> using swap_ranges_result = in_in_result<_Ia, _Ib>;
struct __swap_ranges_fn {
    template<_CXX_IT(_Ia, _Ea), _CXX_IT(_Ib, _Eb)> constexpr swap_ranges_result<_Ia, _Ib> operator()(_Ia __a, _Ea __ea, _Ib __b, _Eb __eb) const { for (; __a != __ea && __b != __eb; ++__a, (void)++__b) ranges::iter_swap(__a, __b); return {std::move(__a), std::move(__b)}; }
    template<input_range _Ra, input_range _Rb> constexpr swap_ranges_result<borrowed_iterator_t<_Ra>, borrowed_iterator_t<_Rb>> operator()(_Ra &&__a, _Rb &&__b) const { return (*this)(_CXX_BE(__a), _CXX_BE(__b)); }
};
_CXX_ALGO(swap_ranges)
template<class _It, class _Out> using unary_transform_result = in_out_result<_It, _Out>;
template<class _Ia, class _Ib, class _Out> using binary_transform_result = in_in_out_result<_Ia, _Ib, _Out>;
struct __transform_fn {
    template<_CXX_IT(_It, _End), weakly_incrementable _Out, class _Fn, class _Pj = identity> constexpr unary_transform_result<_It, _Out> operator()(_It __i, _End __e, _Out __o, _Fn __f, _Pj __p = {}) const
    { for (; __i != __e; ++__i, (void)++__o) *__o = std::__invoke(__f, std::__invoke(__p, *__i)); return {std::move(__i), std::move(__o)}; }
    template<input_range _Rg, weakly_incrementable _Out, class _Fn, class _Pj = identity> requires __p1<_Rg, _Pj, _Fn> constexpr unary_transform_result<borrowed_iterator_t<_Rg>, _Out> operator()(_Rg &&__r, _Out __o, _Fn __f, _Pj __p = {}) const { return (*this)(_CXX_BE(__r), std::move(__o), std::move(__f), std::move(__p)); }
    template<_CXX_IT(_Ia, _Ea), _CXX_IT(_Ib, _Eb), weakly_incrementable _Out, class _Fn, class _Pa = identity, class _Pb = identity> constexpr binary_transform_result<_Ia, _Ib, _Out> operator()(_Ia __a, _Ea __ea, _Ib __b, _Eb __eb, _Out __o, _Fn __f, _Pa __p = {}, _Pb __q = {}) const
    { for (; __a != __ea && __b != __eb; ++__a, (void)++__b, (void)++__o) *__o = std::__invoke(__f, std::__invoke(__p, *__a), std::__invoke(__q, *__b)); return {std::move(__a), std::move(__b), std::move(__o)}; }
    template<input_range _Ra, input_range _Rb, weakly_incrementable _Out, class _Fn, class _Pa = identity, class _Pb = identity> constexpr binary_transform_result<borrowed_iterator_t<_Ra>, borrowed_iterator_t<_Rb>, _Out> operator()(_Ra &&__a, _Rb &&__b, _Out __o, _Fn __f, _Pa __p = {}, _Pb __q = {}) const
    { return (*this)(_CXX_BE(__a), _CXX_BE(__b), std::move(__o), std::move(__f), std::move(__p), std::move(__q)); }
};
_CXX_ALGO(transform)
struct __replace_fn {
    template<_CXX_IT(_It, _End), class _Ta, class _Tb, class _Pj = identity> constexpr _It operator()(_It __i, _End __e, const _Ta &__a, const _Tb &__b, _Pj __p = {}) const { for (; __i != __e; ++__i) if (std::__invoke(__p, *__i) == __a) *__i = __b; return __i; }
    template<input_range _Rg, class _Ta, class _Tb, class _Pj = identity> requires __p0<_Rg, _Pj> constexpr borrowed_iterator_t<_Rg> operator()(_Rg &&__r, const _Ta &__a, const _Tb &__b, _Pj __p = {}) const { return (*this)(_CXX_BE(__r), __a, __b, std::move(__p)); }
};
_CXX_ALGO(replace)
struct __replace_if_fn {
    template<_CXX_IT(_It, _End), class _Pr, class _Tp, class _Pj = identity> constexpr _It operator()(_It __i, _End __e, _Pr __f, const _Tp &__v, _Pj __p = {}) const { for (; __i != __e; ++__i) if (std::__invoke(__f, std::__invoke(__p, *__i))) *__i = __v; return __i; }
    template<input_range _Rg, class _Pr, class _Tp, class _Pj = identity> requires __p1<_Rg, _Pj, _Pr> constexpr borrowed_iterator_t<_Rg> operator()(_Rg &&__r, _Pr __f, const _Tp &__v, _Pj __p = {}) const { return (*this)(_CXX_BE(__r), std::move(__f), __v, std::move(__p)); }
};
_CXX_ALGO(replace_if)
template<class _It, class _Out> using replace_copy_result = in_out_result<_It, _Out>;
struct __replace_copy_fn {
    template<_CXX_IT(_It, _End), class _Ta, class _Tb, weakly_incrementable _Out, class _Pj = identity> constexpr replace_copy_result<_It, _Out> operator()(_It __i, _End __e, _Out __o, const _Ta &__a, const _Tb &__b, _Pj __p = {}) const
    { for (; __i != __e; ++__i, (void)++__o) if (std::__invoke(__p, *__i) == __a) *__o = __b; else *__o = *__i; return {std::move(__i), std::move(__o)}; }
    template<input_range _Rg, class _Ta, class _Tb, weakly_incrementable _Out, class _Pj = identity> requires __p0<_Rg, _Pj> constexpr replace_copy_result<borrowed_iterator_t<_Rg>, _Out> operator()(_Rg &&__r, _Out __o, const _Ta &__a, const _Tb &__b, _Pj __p = {}) const { return (*this)(_CXX_BE(__r), std::move(__o), __a, __b, std::move(__p)); }
};
_CXX_ALGO(replace_copy)
template<class _It, class _Out> using replace_copy_if_result = in_out_result<_It, _Out>;
struct __replace_copy_if_fn {
    template<_CXX_IT(_It, _End), class _Pr, class _Tp, weakly_incrementable _Out, class _Pj = identity> constexpr replace_copy_if_result<_It, _Out> operator()(_It __i, _End __e, _Out __o, _Pr __f, const _Tp &__v, _Pj __p = {}) const
    { for (; __i != __e; ++__i, (void)++__o) if (std::__invoke(__f, std::__invoke(__p, *__i))) *__o = __v; else *__o = *__i; return {std::move(__i), std::move(__o)}; }
    template<input_range _Rg, class _Pr, class _Tp, weakly_incrementable _Out, class _Pj = identity> requires __p1<_Rg, _Pj, _Pr> constexpr replace_copy_if_result<borrowed_iterator_t<_Rg>, _Out> operator()(_Rg &&__r, _Out __o, _Pr __f, const _Tp &__v, _Pj __p = {}) const { return (*this)(_CXX_BE(__r), std::move(__o), std::move(__f), __v, std::move(__p)); }
};
_CXX_ALGO(replace_copy_if)
struct __fill_n_fn { template<class _Tp, input_or_output_iterator _Out> constexpr _Out operator()(_Out __o, iter_difference_t<_Out> __n, const _Tp &__v) const { for (; __n > 0; --__n, (void)++__o) *__o = __v; return __o; } };
_CXX_ALGO(fill_n)
struct __fill_fn {
    template<class _Tp, input_or_output_iterator _Out, sentinel_for<_Out> _End> constexpr _Out operator()(_Out __o, _End __e, const _Tp &__v) const { for (; __o != __e; ++__o) *__o = __v; return __o; }
    template<class _Tp, range _Rg> constexpr borrowed_iterator_t<_Rg> operator()(_Rg &&__r, const _Tp &__v) const { return (*this)(_CXX_BE(__r), __v); }
};
_CXX_ALGO(fill)
struct __generate_n_fn { template<input_or_output_iterator _Out, class _Fn> constexpr _Out operator()(_Out __o, iter_difference_t<_Out> __n, _Fn __f) const { for (; __n > 0; --__n, (void)++__o) *__o = std::__invoke(__f); return __o; } };
_CXX_ALGO(generate_n)
struct __generate_fn {
    template<input_or_output_iterator _Out, sentinel_for<_Out> _End, class _Fn> constexpr _Out operator()(_Out __o, _End __e, _Fn __f) const { for (; __o != __e; ++__o) *__o = std::__invoke(__f); return __o; }
    template<range _Rg, class _Fn> constexpr borrowed_iterator_t<_Rg> operator()(_Rg &&__r, _Fn __f) const { return (*this)(_CXX_BE(__r), std::move(__f)); }
};
_CXX_ALGO(generate)
struct __remove_fn {
    template<_CXX_FW(_It, _End), class _Tp, class _Pj = identity> constexpr subrange<_It> operator()(_It __i, _End __e, const _Tp &__v, _Pj __p = {}) const { const _It __l = ranges::next(__i, __e); return {std::remove_if(__i, __l, [&](auto &&__x) { return bool(std::__invoke(__p, __x) == __v); }), __l}; }
    template<forward_range _Rg, class _Tp, class _Pj = identity> requires __p0<_Rg, _Pj> constexpr borrowed_subrange_t<_Rg> operator()(_Rg &&__r, const _Tp &__v, _Pj __p = {}) const { return (*this)(_CXX_BE(__r), __v, std::move(__p)); }
};
_CXX_ALGO(remove)
template<class _It, class _Out> using remove_copy_result = in_out_result<_It, _Out>;
struct __remove_copy_fn {
    template<_CXX_IT(_It, _End), weakly_incrementable _Out, class _Tp, class _Pj = identity> constexpr remove_copy_result<_It, _Out> operator()(_It __i, _End __e, _Out __o, const _Tp &__v, _Pj __p = {}) const { for (; __i != __e; ++__i) if (!bool(std::__invoke(__p, *__i) == __v)) { *__o = *__i; ++__o; } return {std::move(__i), std::move(__o)}; }
    template<input_range _Rg, weakly_incrementable _Out, class _Tp, class _Pj = identity> requires __p0<_Rg, _Pj> constexpr remove_copy_result<borrowed_iterator_t<_Rg>, _Out> operator()(_Rg &&__r, _Out __o, const _Tp &__v, _Pj __p = {}) const { return (*this)(_CXX_BE(__r), std::move(__o), __v, std::move(__p)); }
};
_CXX_ALGO(remove_copy)
template<class _It, class _Out> using remove_copy_if_result = in_out_result<_It, _Out>;
struct __remove_copy_if_fn {
    template<_CXX_IT(_It, _End), weakly_incrementable _Out, class _Pr, class _Pj = identity> constexpr remove_copy_if_result<_It, _Out> operator()(_It __i, _End __e, _Out __o, _Pr __f, _Pj __p = {}) const { for (; __i != __e; ++__i) if (!bool(std::__invoke(__f, std::__invoke(__p, *__i)))) { *__o = *__i; ++__o; } return {std::move(__i), std::move(__o)}; }
    template<input_range _Rg, weakly_incrementable _Out, class _Pr, class _Pj = identity> requires __p1<_Rg, _Pj, _Pr> constexpr remove_copy_if_result<borrowed_iterator_t<_Rg>, _Out> operator()(_Rg &&__r, _Out __o, _Pr __f, _Pj __p = {}) const { return (*this)(_CXX_BE(__r), std::move(__o), std::move(__f), std::move(__p)); }
};
_CXX_ALGO(remove_copy_if)
template<class _It, class _Out> using unique_copy_result = in_out_result<_It, _Out>;
struct __unique_copy_fn {
    template<_CXX_IT(_It, _End), weakly_incrementable _Out, class _Cmp = ranges::equal_to, class _Pj = identity> constexpr unique_copy_result<_It, _Out> operator()(_It __i, _End __e, _Out __o, _Cmp __c = {}, _Pj __p = {}) const
    {
        if (__i == __e) return {std::move(__i), std::move(__o)};
        iter_value_t<_It> __v = *__i;                       /* the last one that was written */
        *__o = __v;
        ++__o;
        while (++__i != __e) if (!bool(std::__invoke(__c, std::__invoke(__p, *__i), std::__invoke(__p, __v)))) { __v = *__i; *__o = __v; ++__o; }
        return {std::move(__i), std::move(__o)};
    }
    template<input_range _Rg, weakly_incrementable _Out, class _Cmp = ranges::equal_to, class _Pj = identity> requires __p2<_Rg, _Pj, _Cmp> constexpr unique_copy_result<borrowed_iterator_t<_Rg>, _Out> operator()(_Rg &&__r, _Out __o, _Cmp __c = {}, _Pj __p = {}) const { return (*this)(_CXX_BE(__r), std::move(__o), std::move(__c), std::move(__p)); }
};
_CXX_ALGO(unique_copy)

/* ------------------------------------------------------------------ other orders */
struct __reverse_fn {
    template<_CXX_BI(_It, _End)> constexpr _It operator()(_It __i, _End __e) const { const _It __l = ranges::next(__i, __e); for (_It __k = __l; __i != __k && __i != --__k; ++__i) ranges::iter_swap(__i, __k); return __l; }
    template<bidirectional_range _Rg> constexpr borrowed_iterator_t<_Rg> operator()(_Rg &&__r) const { return (*this)(_CXX_BE(__r)); }
};
_CXX_ALGO(reverse)
template<class _It, class _Out> using reverse_copy_result = in_out_result<_It, _Out>;
struct __reverse_copy_fn {
    template<_CXX_BI(_It, _End), weakly_incrementable _Out> constexpr reverse_copy_result<_It, _Out> operator()(_It __b, _End __e, _Out __o) const { const _It __l = ranges::next(__b, __e); for (_It __i = __l; __i != __b; ++__o) *__o = *--__i; return {__l, std::move(__o)}; }
    template<bidirectional_range _Rg, weakly_incrementable _Out> constexpr reverse_copy_result<borrowed_iterator_t<_Rg>, _Out> operator()(_Rg &&__r, _Out __o) const { return (*this)(_CXX_BE(__r), std::move(__o)); }
};
_CXX_ALGO(reverse_copy)
struct __rotate_fn {
    template<permutable _It, sentinel_for<_It> _End> constexpr subrange<_It> operator()(_It __b, _It __m, _End __e) const { const _It __l = ranges::next(__m, __e); return {std::rotate(__b, __m, __l), __l}; }
    template<forward_range _Rg> constexpr borrowed_subrange_t<_Rg> operator()(_Rg &&__r, iterator_t<_Rg> __m) const { return (*this)(ranges::begin(__r), std::move(__m), ranges::end(__r)); }
};
_CXX_ALGO(rotate)
template<class _It, class _Out> using rotate_copy_result = in_out_result<_It, _Out>;
struct __rotate_copy_fn {
    template<_CXX_FW(_It, _End), weakly_incrementable _Out> constexpr rotate_copy_result<_It, _Out> operator()(_It __b, _It __m, _End __e, _Out __o) const { auto __c = ranges::copy(__m, __e, std::move(__o)); return {std::move(__c.in), ranges::copy(__b, __m, std::move(__c.out)).out}; }
    template<forward_range _Rg, weakly_incrementable _Out> constexpr rotate_copy_result<borrowed_iterator_t<_Rg>, _Out> operator()(_Rg &&__r, iterator_t<_Rg> __m, _Out __o) const { return (*this)(ranges::begin(__r), std::move(__m), ranges::end(__r), std::move(__o)); }
};
_CXX_ALGO(rotate_copy)
struct __shuffle_fn {
    template<_CXX_RA(_It, _End), class _Gen> _It operator()(_It __i, _End __e, _Gen &&__g) const { const _It __l = ranges::next(__i, __e); std::shuffle(__i, __l, __g); return __l; }
    template<random_access_range _Rg, class _Gen> borrowed_iterator_t<_Rg> operator()(_Rg &&__r, _Gen &&__g) const { return (*this)(_CXX_BE(__r), __g); }
};
_CXX_ALGO(shuffle)
struct __sample_fn {
    template<_CXX_IT(_It, _End), weakly_incrementable _Out, class _Gen> requires (forward_iterator<_It> || random_access_iterator<_Out>) _Out operator()(_It __i, _End __e, _Out __o, iter_difference_t<_It> __n, _Gen &&__g) const { return std::sample(__i, ranges::next(__i, __e), std::move(__o), __n, __g); }
    template<input_range _Rg, weakly_incrementable _Out, class _Gen> requires (forward_range<_Rg> || random_access_iterator<_Out>) _Out operator()(_Rg &&__r, _Out __o, range_difference_t<_Rg> __n, _Gen &&__g) const { return (*this)(_CXX_BE(__r), std::move(__o), __n, __g); }
};
_CXX_ALGO(sample)
/* sorting up to a place in the middle */
#define _CXX_MIDDLE(__name, __iter, __range) \
struct __##__name##_fn { \
    template<__iter _It, sentinel_for<_It> _End, class _Cmp = ranges::less, class _Pj = identity> constexpr _It operator()(_It __b, _It __m, _End __e, _Cmp __c = {}, _Pj __p = {}) const { const _It __l = ranges::next(__m, __e); std::__name(__b, __m, __l, __by{__c, __p}); return __l; } \
    template<__range _Rg, class _Cmp = ranges::less, class _Pj = identity> requires __p2<_Rg, _Pj, _Cmp> constexpr borrowed_iterator_t<_Rg> operator()(_Rg &&__r, iterator_t<_Rg> __m, _Cmp __c = {}, _Pj __p = {}) const { return (*this)(ranges::begin(__r), std::move(__m), ranges::end(__r), std::move(__c), std::move(__p)); } \
}; \
_CXX_ALGO(__name)
_CXX_MIDDLE(partial_sort, random_access_iterator, random_access_range)
_CXX_MIDDLE(nth_element, random_access_iterator, random_access_range)
_CXX_MIDDLE(inplace_merge, bidirectional_iterator, bidirectional_range)
#undef _CXX_MIDDLE
template<class _It, class _Out> using partial_sort_copy_result = in_out_result<_It, _Out>;
struct __partial_sort_copy_fn {
    template<_CXX_IT(_Ia, _Ea), _CXX_RA(_Ib, _Eb), class _Cmp = ranges::less, class _Pa = identity, class _Pb = identity> constexpr partial_sort_copy_result<_Ia, _Ib> operator()(_Ia __a, _Ea __ea, _Ib __b, _Eb __eb, _Cmp __c = {}, _Pa __p = {}, _Pb __q = {}) const
    {
        _Ib __o = __b;
        for (; __a != __ea && __o != __eb; ++__a, (void)++__o) *__o = *__a;
        ranges::make_heap(__b, __o, std::ref(__c), std::ref(__q));
        if (__o != __b) for (; __a != __ea; ++__a) if (std::__invoke(__c, std::__invoke(__p, *__a), std::__invoke(__q, *__b))) { ranges::pop_heap(__b, __o, std::ref(__c), std::ref(__q)); *(__o - 1) = *__a; ranges::push_heap(__b, __o, std::ref(__c), std::ref(__q)); }
        ranges::sort_heap(__b, __o, std::ref(__c), std::ref(__q));
        return {ranges::next(std::move(__a), __ea), std::move(__o)};
    }
    template<input_range _Ra, random_access_range _Rb, class _Cmp = ranges::less, class _Pa = identity, class _Pb = identity> constexpr partial_sort_copy_result<borrowed_iterator_t<_Ra>, borrowed_iterator_t<_Rb>> operator()(_Ra &&__a, _Rb &&__b, _Cmp __c = {}, _Pa __p = {}, _Pb __q = {}) const
    { return (*this)(_CXX_BE(__a), _CXX_BE(__b), std::move(__c), std::move(__p), std::move(__q)); }
};
_CXX_ALGO(partial_sort_copy)
template<class _It, class _Oa, class _Ob> using partition_copy_result = in_out_out_result<_It, _Oa, _Ob>;
struct __partition_copy_fn {
    template<_CXX_IT(_It, _End), weakly_incrementable _Oa, weakly_incrementable _Ob, class _Pr, class _Pj = identity> constexpr partition_copy_result<_It, _Oa, _Ob> operator()(_It __i, _End __e, _Oa __a, _Ob __b, _Pr __f, _Pj __p = {}) const
    { for (; __i != __e; ++__i) if (std::__invoke(__f, std::__invoke(__p, *__i))) { *__a = *__i; ++__a; } else { *__b = *__i; ++__b; } return {std::move(__i), std::move(__a), std::move(__b)}; }
    template<input_range _Rg, weakly_incrementable _Oa, weakly_incrementable _Ob, class _Pr, class _Pj = identity> requires __p1<_Rg, _Pj, _Pr> constexpr partition_copy_result<borrowed_iterator_t<_Rg>, _Oa, _Ob> operator()(_Rg &&__r, _Oa __a, _Ob __b, _Pr __f, _Pj __p = {}) const { return (*this)(_CXX_BE(__r), std::move(__a), std::move(__b), std::move(__f), std::move(__p)); }
};
_CXX_ALGO(partition_copy)
template<class _It> using next_permutation_result = in_found_result<_It>;
template<class _It> using prev_permutation_result = in_found_result<_It>;
#define _CXX_PERMUTATION(__name) \
struct __##__name##_fn { \
    template<_CXX_BI(_It, _End), class _Cmp = ranges::less, class _Pj = identity> constexpr in_found_result<_It> operator()(_It __i, _End __e, _Cmp __c = {}, _Pj __p = {}) const { const _It __l = ranges::next(__i, __e); const bool __f = std::__name(__i, __l, __by{__c, __p}); return {__l, __f}; } \
    template<bidirectional_range _Rg, class _Cmp = ranges::less, class _Pj = identity> requires __p2<_Rg, _Pj, _Cmp> constexpr in_found_result<borrowed_iterator_t<_Rg>> operator()(_Rg &&__r, _Cmp __c = {}, _Pj __p = {}) const { return (*this)(_CXX_BE(__r), std::move(__c), std::move(__p)); } \
}; \
_CXX_ALGO(__name)
_CXX_PERMUTATION(next_permutation)
_CXX_PERMUTATION(prev_permutation)
#undef _CXX_PERMUTATION

/* ------------------------------------------------------------------ two sorted ranges */
struct __includes_fn {
    template<_CXX_IT(_Ia, _Ea), _CXX_IT(_Ib, _Eb), class _Pa = identity, class _Pb = identity, class _Cmp = ranges::less> constexpr bool operator()(_Ia __a, _Ea __ea, _Ib __b, _Eb __eb, _Cmp __c = {}, _Pa __p = {}, _Pb __q = {}) const
    {
        for (; __b != __eb; ++__a) {
            if (__a == __ea || bool(std::__invoke(__c, std::__invoke(__q, *__b), std::__invoke(__p, *__a)))) return false;
            if (!bool(std::__invoke(__c, std::__invoke(__p, *__a), std::__invoke(__q, *__b)))) ++__b;
        }
        return true;
    }
    template<input_range _Ra, input_range _Rb, class _Pa = identity, class _Pb = identity, class _Cmp = ranges::less> constexpr bool operator()(_Ra &&__a, _Rb &&__b, _Cmp __c = {}, _Pa __p = {}, _Pb __q = {}) const { return (*this)(_CXX_BE(__a), _CXX_BE(__b), std::move(__c), std::move(__p), std::move(__q)); }
};
_CXX_ALGO(includes)
/* merge and the set operations differ in what they write: of an element only in the first, only in the second, in both; and what they do with the rest */
#define _CXX_SETS(__name, __only_a, __only_b, __both, __rest_a, __rest_b, __result, __give) \
struct __##__name##_fn { \
    template<_CXX_IT(_Ia, _Ea), _CXX_IT(_Ib, _Eb), weakly_incrementable _Out, class _Cmp = ranges::less, class _Pa = identity, class _Pb = identity> constexpr auto operator()(_Ia __a, _Ea __ea, _Ib __b, _Eb __eb, _Out __o, _Cmp __c = {}, _Pa __p = {}, _Pb __q = {}) const \
    { \
        while (__a != __ea && __b != __eb) { \
            if (std::__invoke(__c, std::__invoke(__p, *__a), std::__invoke(__q, *__b))) { __only_a ++__a; } \
            else if (std::__invoke(__c, std::__invoke(__q, *__b), std::__invoke(__p, *__a))) { __only_b ++__b; } \
            else { __both } \
        } \
        __rest_a __rest_b \
        __give; \
    } \
    template<input_range _Ra, input_range _Rb, weakly_incrementable _Out, class _Cmp = ranges::less, class _Pa = identity, class _Pb = identity> constexpr auto operator()(_Ra &&__a, _Rb &&__b, _Out __o, _Cmp __c = {}, _Pa __p = {}, _Pb __q = {}) const \
    { using _Ia = borrowed_iterator_t<_Ra>; using _Ib [[maybe_unused]] = borrowed_iterator_t<_Rb>; return static_cast<__result>((*this)(_CXX_BE(__a), _CXX_BE(__b), std::move(__o), std::move(__c), std::move(__p), std::move(__q))); } \
}; \
_CXX_ALGO(__name)
#define _CXX_PUT(__x) *__o = *__x; ++__o;
#define _CXX_TWO in_in_out_result<_Ia, _Ib, _Out>
template<class _Ia, class _Ib, class _Out> using merge_result = in_in_out_result<_Ia, _Ib, _Out>;
template<class _Ia, class _Ib, class _Out> using set_union_result = in_in_out_result<_Ia, _Ib, _Out>;
template<class _Ia, class _Ib, class _Out> using set_intersection_result = in_in_out_result<_Ia, _Ib, _Out>;
template<class _Ia, class _Ib, class _Out> using set_symmetric_difference_result = in_in_out_result<_Ia, _Ib, _Out>;
template<class _It, class _Out> using set_difference_result = in_out_result<_It, _Out>;
#define _CXX_REST_A for (; __a != __ea; ++__a) { _CXX_PUT(__a) }
#define _CXX_REST_B for (; __b != __eb; ++__b) { _CXX_PUT(__b) }
#define _CXX_GIVE_TWO return _CXX_TWO{ranges::next(std::move(__a), __ea), ranges::next(std::move(__b), __eb), std::move(__o)}
_CXX_SETS(merge, _CXX_PUT(__a), _CXX_PUT(__b), _CXX_PUT(__a) ++__a;, _CXX_REST_A, _CXX_REST_B, _CXX_TWO, _CXX_GIVE_TWO)
_CXX_SETS(set_union, _CXX_PUT(__a), _CXX_PUT(__b), _CXX_PUT(__a) ++__a; ++__b;, _CXX_REST_A, _CXX_REST_B, _CXX_TWO, _CXX_GIVE_TWO)
_CXX_SETS(set_intersection, , , _CXX_PUT(__a) ++__a; ++__b;, , , _CXX_TWO, _CXX_GIVE_TWO)
_CXX_SETS(set_symmetric_difference, _CXX_PUT(__a), _CXX_PUT(__b), ++__a; ++__b;, _CXX_REST_A, _CXX_REST_B, _CXX_TWO, _CXX_GIVE_TWO)
#define _CXX_ONLY_A in_out_result<_Ia, _Out>
#define _CXX_GIVE_ONE return _CXX_ONLY_A{std::move(__a), std::move(__o)}
_CXX_SETS(set_difference, _CXX_PUT(__a), , ++__a; ++__b;, _CXX_REST_A, , _CXX_ONLY_A, _CXX_GIVE_ONE)
#undef _CXX_SETS
#undef _CXX_PUT
#undef _CXX_TWO
#undef _CXX_REST_A
#undef _CXX_REST_B
#undef _CXX_GIVE_TWO
#undef _CXX_ONLY_A
#undef _CXX_GIVE_ONE

/* ------------------------------------------------------------------ smallest and largest */
#define _CXX_MINMAX(__name, __test) \
struct __##__name##_fn { \
    template<class _Tp, class _Pj = identity, class _Cmp = ranges::less> constexpr const _Tp &operator()(const _Tp &__a, const _Tp &__b, _Cmp __c = {}, _Pj __p = {}) const { return bool(__test(__b, __a)) ? __b : __a; } \
    template<copyable _Tp, class _Pj = identity, class _Cmp = ranges::less> constexpr _Tp operator()(initializer_list<_Tp> __l, _Cmp __c = {}, _Pj __p = {}) const { return (*this)(subrange(__l.begin(), __l.end()), std::move(__c), std::move(__p)); } \
    template<input_range _Rg, class _Pj = identity, class _Cmp = ranges::less> requires __p2<_Rg, _Pj, _Cmp> constexpr range_value_t<_Rg> operator()(_Rg &&__r, _Cmp __c = {}, _Pj __p = {}) const \
    { \
        auto __i = ranges::begin(__r); \
        const auto __e = ranges::end(__r); \
        range_value_t<_Rg> __m(*__i); \
        while (++__i != __e) if (__test(*__i, __m)) __m = *__i; \
        return __m; \
    } \
}; \
_CXX_ALGO(__name)
#define _CXX_LESS(__x, __y) std::__invoke(__c, std::__invoke(__p, __x), std::__invoke(__p, __y))
#define _CXX_MORE(__x, __y) std::__invoke(__c, std::__invoke(__p, __y), std::__invoke(__p, __x))
_CXX_MINMAX(min, _CXX_LESS)
_CXX_MINMAX(max, _CXX_MORE)
#undef _CXX_MINMAX
template<class _Tp> using minmax_result = min_max_result<_Tp>;
struct __minmax_fn {
    template<class _Tp, class _Pj = identity, class _Cmp = ranges::less> constexpr minmax_result<const _Tp &> operator()(const _Tp &__a, const _Tp &__b, _Cmp __c = {}, _Pj __p = {}) const { if (_CXX_LESS(__b, __a)) return {__b, __a}; return {__a, __b}; }
    template<copyable _Tp, class _Pj = identity, class _Cmp = ranges::less> constexpr minmax_result<_Tp> operator()(initializer_list<_Tp> __l, _Cmp __c = {}, _Pj __p = {}) const { return (*this)(subrange(__l.begin(), __l.end()), std::move(__c), std::move(__p)); }
    template<input_range _Rg, class _Pj = identity, class _Cmp = ranges::less> requires __p2<_Rg, _Pj, _Cmp> constexpr minmax_result<range_value_t<_Rg>> operator()(_Rg &&__r, _Cmp __c = {}, _Pj __p = {}) const
    {
        auto __i = ranges::begin(__r);
        const auto __e = ranges::end(__r);
        range_value_t<_Rg> __first(*__i);
        minmax_result<range_value_t<_Rg>> __m{__first, __first};
        while (++__i != __e) {
            range_value_t<_Rg> __v(*__i);
            if (_CXX_LESS(__v, __m.min)) __m.min = __v;
            if (!bool(_CXX_LESS(__v, __m.max))) __m.max = std::move(__v);
        }
        return __m;
    }
};
_CXX_ALGO(minmax)
struct __clamp_fn { template<class _Tp, class _Pj = identity, class _Cmp = ranges::less> constexpr const _Tp &operator()(const _Tp &__v, const _Tp &__a, const _Tp &__b, _Cmp __c = {}, _Pj __p = {}) const { return bool(_CXX_LESS(__v, __a)) ? __a : bool(_CXX_LESS(__b, __v)) ? __b : __v; } };
_CXX_ALGO(clamp)
#undef _CXX_LESS
#undef _CXX_MORE

#ifdef _CXX23
/* ------------------------------------------------------------------ C++23 */
#define _CXX_LAST(__name, __with, __arg, __test) \
struct __##__name##_fn { \
    template<_CXX_FW(_It, _End), class _Tp, class _Pj = identity> constexpr subrange<_It> operator()(_It __i, _End __e, __arg, _Pj __p = {}) const { _It __f = __i; bool __found = false; for (; __i != __e; ++__i) if (__test) { __f = __i; __found = true; } return {__found ? __f : __i, __i}; } \
    template<forward_range _Rg, class _Tp, class _Pj = identity> requires __p0<_Rg, _Pj> constexpr borrowed_subrange_t<_Rg> operator()(_Rg &&__r, __arg, _Pj __p = {}) const { return (*this)(_CXX_BE(__r), __with, std::move(__p)); } \
}; \
_CXX_ALGO(__name)
_CXX_LAST(find_last, __v, const _Tp &__v, std::__invoke(__p, *__i) == __v)
_CXX_LAST(find_last_if, std::move(__v), _Tp __v, std::__invoke(__v, std::__invoke(__p, *__i)))
_CXX_LAST(find_last_if_not, std::move(__v), _Tp __v, !bool(std::__invoke(__v, std::__invoke(__p, *__i))))
#undef _CXX_LAST
struct __contains_fn {
    template<_CXX_IT(_It, _End), class _Tp, class _Pj = identity> constexpr bool operator()(_It __i, _End __e, const _Tp &__v, _Pj __p = {}) const { return ranges::find(std::move(__i), __e, __v, std::move(__p)) != __e; }
    template<input_range _Rg, class _Tp, class _Pj = identity> requires __p0<_Rg, _Pj> constexpr bool operator()(_Rg &&__r, const _Tp &__v, _Pj __p = {}) const { return (*this)(_CXX_BE(__r), __v, std::move(__p)); }
};
_CXX_ALGO(contains)
struct __contains_subrange_fn {
    template<_CXX_FW(_Ia, _Ea), _CXX_FW(_Ib, _Eb), class _Pr = ranges::equal_to, class _Pa = identity, class _Pb = identity> constexpr bool operator()(_Ia __a, _Ea __ea, _Ib __b, _Eb __eb, _Pr __f = {}, _Pa __p = {}, _Pb __q = {}) const { return __b == __eb || !ranges::search(__a, __ea, __b, __eb, std::move(__f), std::move(__p), std::move(__q)).empty(); }
    template<forward_range _Ra, forward_range _Rb, class _Pr = ranges::equal_to, class _Pa = identity, class _Pb = identity> constexpr bool operator()(_Ra &&__a, _Rb &&__b, _Pr __f = {}, _Pa __p = {}, _Pb __q = {}) const { return (*this)(_CXX_BE(__a), _CXX_BE(__b), std::move(__f), std::move(__p), std::move(__q)); }
};
_CXX_ALGO(contains_subrange)
struct __starts_with_fn {
    template<_CXX_IT(_Ia, _Ea), _CXX_IT(_Ib, _Eb), class _Pr = ranges::equal_to, class _Pa = identity, class _Pb = identity> constexpr bool operator()(_Ia __a, _Ea __ea, _Ib __b, _Eb __eb, _Pr __f = {}, _Pa __p = {}, _Pb __q = {}) const { return ranges::mismatch(std::move(__a), __ea, std::move(__b), __eb, std::move(__f), std::move(__p), std::move(__q)).in2 == __eb; }
    template<input_range _Ra, input_range _Rb, class _Pr = ranges::equal_to, class _Pa = identity, class _Pb = identity> constexpr bool operator()(_Ra &&__a, _Rb &&__b, _Pr __f = {}, _Pa __p = {}, _Pb __q = {}) const { return (*this)(_CXX_BE(__a), _CXX_BE(__b), std::move(__f), std::move(__p), std::move(__q)); }
};
_CXX_ALGO(starts_with)
struct __ends_with_fn {
    template<_CXX_FW(_Ia, _Ea), _CXX_FW(_Ib, _Eb), class _Pr = ranges::equal_to, class _Pa = identity, class _Pb = identity> constexpr bool operator()(_Ia __a, _Ea __ea, _Ib __b, _Eb __eb, _Pr __f = {}, _Pa __p = {}, _Pb __q = {}) const
    {
        const auto __na = ranges::distance(__a, __ea), __nb = static_cast<remove_const_t<decltype(__na)>>(ranges::distance(__b, __eb));
        return __na >= __nb && ranges::equal(ranges::next(__a, __na - __nb), __ea, __b, __eb, std::move(__f), std::move(__p), std::move(__q));
    }
    template<forward_range _Ra, forward_range _Rb, class _Pr = ranges::equal_to, class _Pa = identity, class _Pb = identity> constexpr bool operator()(_Ra &&__a, _Rb &&__b, _Pr __f = {}, _Pa __p = {}, _Pb __q = {}) const { return (*this)(_CXX_BE(__a), _CXX_BE(__b), std::move(__f), std::move(__p), std::move(__q)); }
};
_CXX_ALGO(ends_with)
#define _CXX_SHIFT(__name, __give) \
struct __##__name##_fn { \
    template<permutable _It, sentinel_for<_It> _End> constexpr subrange<_It> operator()(_It __i, _End __e, iter_difference_t<_It> __n) const { const _It __l = ranges::next(__i, __e); return __give; } \
    template<forward_range _Rg> constexpr borrowed_subrange_t<_Rg> operator()(_Rg &&__r, range_difference_t<_Rg> __n) const { return (*this)(_CXX_BE(__r), __n); } \
}; \
_CXX_ALGO(__name)
_CXX_SHIFT(shift_left, subrange<_It>(__i, std::shift_left(__i, __l, __n)))
_CXX_SHIFT(shift_right, subrange<_It>(std::shift_right(__i, __l, __n), __l))
#undef _CXX_SHIFT
template<class _It, class _Tp> using fold_left_with_iter_result = in_value_result<_It, _Tp>;
template<class _It, class _Tp> using fold_left_first_with_iter_result = in_value_result<_It, _Tp>;
struct __fold_left_with_iter_fn {
    template<_CXX_IT(_It, _End), class _Tp, class _Fn> constexpr auto operator()(_It __i, _End __e, _Tp __v, _Fn __f) const
    {
        using _Up = decay_t<invoke_result_t<_Fn &, _Tp, iter_reference_t<_It>>>;
        if (__i == __e) return in_value_result<_It, _Up>{std::move(__i), _Up(std::move(__v))};
        _Up __a = std::__invoke(__f, std::move(__v), *__i);
        while (++__i != __e) __a = std::__invoke(__f, std::move(__a), *__i);
        return in_value_result<_It, _Up>{std::move(__i), std::move(__a)};
    }
    template<input_range _Rg, class _Tp, class _Fn> constexpr auto operator()(_Rg &&__r, _Tp __v, _Fn __f) const
    { auto __x = (*this)(_CXX_BE(__r), std::move(__v), std::move(__f)); return in_value_result<borrowed_iterator_t<_Rg>, decltype(__x.value)>{std::move(__x.in), std::move(__x.value)}; }
};
_CXX_ALGO(fold_left_with_iter)
struct __fold_left_fn {
    template<_CXX_IT(_It, _End), class _Tp, class _Fn> constexpr auto operator()(_It __i, _End __e, _Tp __v, _Fn __f) const { return ranges::fold_left_with_iter(std::move(__i), __e, std::move(__v), std::move(__f)).value; }
    template<input_range _Rg, class _Tp, class _Fn> constexpr auto operator()(_Rg &&__r, _Tp __v, _Fn __f) const { return (*this)(_CXX_BE(__r), std::move(__v), std::move(__f)); }
};
_CXX_ALGO(fold_left)
struct __fold_left_first_fn {
    template<_CXX_IT(_It, _End), class _Fn> constexpr auto operator()(_It __i, _End __e, _Fn __f) const
    {
        using _Up = decltype(ranges::fold_left(std::move(__i), __e, iter_value_t<_It>(*__i), __f));
        if (__i == __e) return optional<_Up>();
        optional<_Up> __v(in_place, *__i);
        while (++__i != __e) *__v = std::__invoke(__f, std::move(*__v), *__i);
        return __v;
    }
    template<input_range _Rg, class _Fn> constexpr auto operator()(_Rg &&__r, _Fn __f) const { return (*this)(_CXX_BE(__r), std::move(__f)); }
};
_CXX_ALGO(fold_left_first)
struct __fold_right_fn {
    template<_CXX_BI(_It, _End), class _Tp, class _Fn> constexpr auto operator()(_It __b, _End __e, _Tp __v, _Fn __f) const
    {
        using _Up = decay_t<invoke_result_t<_Fn &, iter_reference_t<_It>, _Tp>>;
        _It __i = ranges::next(__b, __e);
        if (__i == __b) return _Up(std::move(__v));
        --__i;
        _Up __a = std::__invoke(__f, *__i, std::move(__v));
        while (__i != __b) { --__i; __a = std::__invoke(__f, *__i, std::move(__a)); }
        return __a;
    }
    template<bidirectional_range _Rg, class _Tp, class _Fn> constexpr auto operator()(_Rg &&__r, _Tp __v, _Fn __f) const { return (*this)(_CXX_BE(__r), std::move(__v), std::move(__f)); }
};
_CXX_ALGO(fold_right)
struct __fold_right_last_fn {
    template<_CXX_BI(_It, _End), class _Fn> constexpr auto operator()(_It __b, _End __e, _Fn __f) const
    {
        using _Up = decltype(ranges::fold_right(__b, __e, iter_value_t<_It>(*__b), __f));
        if (__b == __e) return optional<_Up>();
        const _It __l = ranges::prev(ranges::next(__b, __e));
        return optional<_Up>(in_place, ranges::fold_right(__b, __l, iter_value_t<_It>(*__l), std::move(__f)));
    }
    template<bidirectional_range _Rg, class _Fn> constexpr auto operator()(_Rg &&__r, _Fn __f) const { return (*this)(_CXX_BE(__r), std::move(__f)); }
};
_CXX_ALGO(fold_right_last)
#endif
#undef _CXX_IT
#undef _CXX_FW
#undef _CXX_BI
#undef _CXX_RA
#undef _CXX_BE
#undef _CXX_ALGO

}
}

#endif
#endif
