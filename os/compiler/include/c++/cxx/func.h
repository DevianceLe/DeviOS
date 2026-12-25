/* cxx/func.h -- plus, less, equal_to ... (part of <functional>; the ordered containers need less) */
#ifndef _CXX_FUNC_H
#define _CXX_FUNC_H

#include <cxx/move.h>
#include <cxx/cmp3.h>

namespace std {

#ifdef _CXX20
#define _CXX_ARG_TYPES(result)
#else
#define _CXX_ARG_TYPES(result) using first_argument_type = _Tp; using second_argument_type = _Tp; using result_type = result;
#endif
#define _CXX_BINARY(name, op, result) \
    template<class _Tp = void> struct name { _CXX_ARG_TYPES(result) constexpr result operator()(const _Tp &__a, const _Tp &__b) const { return __a op __b; } }; \
    template<> struct name<void> { \
        using is_transparent = void; \
        template<class _Ta, class _Tb> constexpr auto operator()(_Ta &&__a, _Tb &&__b) const noexcept(noexcept(static_cast<_Ta &&>(__a) op static_cast<_Tb &&>(__b))) -> decltype(static_cast<_Ta &&>(__a) op static_cast<_Tb &&>(__b)) { return static_cast<_Ta &&>(__a) op static_cast<_Tb &&>(__b); } \
    };
_CXX_BINARY(plus, +, _Tp)
_CXX_BINARY(minus, -, _Tp)
_CXX_BINARY(multiplies, *, _Tp)
_CXX_BINARY(divides, /, _Tp)
_CXX_BINARY(modulus, %, _Tp)
_CXX_BINARY(bit_and, &, _Tp)
_CXX_BINARY(bit_or, |, _Tp)
_CXX_BINARY(bit_xor, ^, _Tp)
_CXX_BINARY(equal_to, ==, bool)
_CXX_BINARY(not_equal_to, !=, bool)
_CXX_BINARY(less, <, bool)
_CXX_BINARY(greater, >, bool)
_CXX_BINARY(less_equal, <=, bool)
_CXX_BINARY(greater_equal, >=, bool)
_CXX_BINARY(logical_and, &&, bool)
_CXX_BINARY(logical_or, ||, bool)
#undef _CXX_BINARY
#undef _CXX_ARG_TYPES
#ifdef _CXX20
#define _CXX_ARG_TYPES(result)
#else
#define _CXX_ARG_TYPES(result) using argument_type = _Tp; using result_type = result;
#endif
#define _CXX_UNARY(name, op, result) \
    template<class _Tp = void> struct name { _CXX_ARG_TYPES(result) constexpr result operator()(const _Tp &__a) const { return op __a; } }; \
    template<> struct name<void> { \
        using is_transparent = void; \
        template<class _Ta> constexpr auto operator()(_Ta &&__a) const noexcept(noexcept(op static_cast<_Ta &&>(__a))) -> decltype(op static_cast<_Ta &&>(__a)) { return op static_cast<_Ta &&>(__a); } \
    };
_CXX_UNARY(negate, -, _Tp)
_CXX_UNARY(bit_not, ~, _Tp)
_CXX_UNARY(logical_not, !, bool)
#undef _CXX_UNARY
#undef _CXX_ARG_TYPES

#ifdef _CXX20
struct identity { using is_transparent = void; template<class _Tp> [[nodiscard]] constexpr _Tp &&operator()(_Tp &&__v) const noexcept { return static_cast<_Tp &&>(__v); } };
#endif

/* does this comparison take other types than the key? */
template<class _Cmp, class = void> inline constexpr bool __transparent = false;
template<class _Cmp> inline constexpr bool __transparent<_Cmp, void_t<typename _Cmp::is_transparent>> = true;
template<class _Cmp> using __need_transparent = enable_if_t<__transparent<_Cmp>, int>;

/* the type of an object's operator() without its class */
template<class> struct __call_type {};
#define _CXX_CALL_TYPE(__q) \
    template<class _Rp, class _Tp, class... _Args> struct __call_type<_Rp (_Tp::*)(_Args...) __q> { using type = _Rp(_Args...); }; \
    template<class _Rp, class _Tp, class... _Args> struct __call_type<_Rp (_Tp::*)(_Args...) __q noexcept> { using type = _Rp(_Args...); };
_CXX_CALL_TYPE()
_CXX_CALL_TYPE(const)
_CXX_CALL_TYPE(&)
_CXX_CALL_TYPE(const &)
#undef _CXX_CALL_TYPE

}

#endif
