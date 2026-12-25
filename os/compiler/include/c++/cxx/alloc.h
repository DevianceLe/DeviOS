/* cxx/alloc.h -- allocator, allocator_traits, and making and ending objects in raw memory
 * (part of <memory>; every container needs it) */
#ifndef _CXX_ALLOC_H
#define _CXX_ALLOC_H

#include <cstddef>
#include <new>
#include <cxx/algobase.h>

namespace std {

/* ------------------------------------------------------------------ one object */
#ifdef _CXX20
template<class _Tp, class... _Args> constexpr auto construct_at(_Tp *__p, _Args &&...__args) -> decltype(::new (static_cast<void *>(nullptr)) _Tp(std::declval<_Args>()...))
{ return ::new (const_cast<void *>(static_cast<const volatile void *>(__p))) _Tp(static_cast<_Args &&>(__args)...); }
#define _CXX_CONSTRUCT(p, ...) std::construct_at(p, __VA_ARGS__)
#else
#define _CXX_CONSTRUCT(p, ...) ::new (const_cast<void *>(static_cast<const volatile void *>(p))) remove_reference_t<decltype(*p)>(__VA_ARGS__)
#endif
template<class _Tp> _CXX20C void destroy_at(_Tp *__p)
{
    if constexpr (is_array_v<_Tp>) { for (auto &__e : *__p) std::destroy_at(__builtin_addressof(__e)); }
    else __p->~_Tp();
}

/* ------------------------------------------------------------------ allocator */
template<class _Tp> class allocator {
public:
    using value_type = _Tp;
    using size_type = size_t;
    using difference_type = ptrdiff_t;
    using propagate_on_container_move_assignment = true_type;
    using is_always_equal = true_type;
#ifndef _CXX20
    using pointer = _Tp *;
    using const_pointer = const _Tp *;
    using reference = _Tp &;
    using const_reference = const _Tp &;
    template<class _Up> struct rebind { using other = allocator<_Up>; };
    _Tp *address(_Tp &__x) const noexcept { return __builtin_addressof(__x); }
    const _Tp *address(const _Tp &__x) const noexcept { return __builtin_addressof(__x); }
    size_t max_size() const noexcept { return size_t(-1) / 2 / sizeof(_Tp); }
    template<class _Up, class... _Args> void construct(_Up *__p, _Args &&...__args) { ::new (static_cast<void *>(__p)) _Up(static_cast<_Args &&>(__args)...); }
    template<class _Up> void destroy(_Up *__p) { __p->~_Up(); }
#endif
    constexpr allocator() noexcept {}
    constexpr allocator(const allocator &) noexcept {}
    template<class _Up> constexpr allocator(const allocator<_Up> &) noexcept {}
    _CXX20C ~allocator() {}
    constexpr allocator &operator=(const allocator &) noexcept { return *this; }
    [[nodiscard]] _CXX20C _Tp *allocate(size_t __n)
    {
        if (__n > size_t(-1) / 2 / sizeof(_Tp)) {
            if (__n > size_t(-1) / sizeof(_Tp)) std::__throw_bad_array_new_length();
            std::__throw_bad_alloc();
        }
        if constexpr (alignof(_Tp) > 16) return static_cast<_Tp *>(::operator new(__n * sizeof(_Tp), align_val_t(alignof(_Tp))));
        else return static_cast<_Tp *>(::operator new(__n * sizeof(_Tp)));
    }
#ifndef _CXX20
    _Tp *allocate(size_t __n, const void *) { return allocate(__n); }
#endif
    _CXX20C void deallocate(_Tp *__p, size_t __n)
    {
        if constexpr (alignof(_Tp) > 16) ::operator delete(__p, __n * sizeof(_Tp), align_val_t(alignof(_Tp)));
        else ::operator delete(__p, __n * sizeof(_Tp));
    }
};
template<> class allocator<void> {
public:
    using value_type = void;
    using size_type = size_t;
    using difference_type = ptrdiff_t;
    using propagate_on_container_move_assignment = true_type;
    using is_always_equal = true_type;
#ifndef _CXX20
    using pointer = void *;
    using const_pointer = const void *;
    template<class _Up> struct rebind { using other = allocator<_Up>; };
#endif
    constexpr allocator() noexcept = default;
    template<class _Up> constexpr allocator(const allocator<_Up> &) noexcept {}
};
template<class _Tp, class _Up> constexpr bool operator==(const allocator<_Tp> &, const allocator<_Up> &) noexcept { return true; }
#ifndef _CXX_SPACESHIP
template<class _Tp, class _Up> constexpr bool operator!=(const allocator<_Tp> &, const allocator<_Up> &) noexcept { return false; }
#endif

/* ------------------------------------------------------------------ pointer_traits */
template<class _Ptr, class = void> struct __ptr_element {};
template<template<class, class...> class _Tmpl, class _Tp, class... _Args> struct __ptr_element<_Tmpl<_Tp, _Args...>, void> { using type = _Tp; };
template<class _Ptr, class = void> struct __ptr_elem { using type = typename __ptr_element<_Ptr>::type; };
template<class _Ptr> struct __ptr_elem<_Ptr, void_t<typename _Ptr::element_type>> { using type = typename _Ptr::element_type; };
template<class _Ptr, class = void> struct __ptr_diff { using type = ptrdiff_t; };
template<class _Ptr> struct __ptr_diff<_Ptr, void_t<typename _Ptr::difference_type>> { using type = typename _Ptr::difference_type; };
template<class _Ptr, class _Up> struct __ptr_first {};
template<template<class, class...> class _Tmpl, class _Tp, class... _Args, class _Up> struct __ptr_first<_Tmpl<_Tp, _Args...>, _Up> { using type = _Tmpl<_Up, _Args...>; };
template<class _Ptr, class _Up, class = void> struct __ptr_rebind { using type = typename __ptr_first<_Ptr, _Up>::type; };
template<class _Ptr, class _Up> struct __ptr_rebind<_Ptr, _Up, void_t<typename _Ptr::template rebind<_Up>>> { using type = typename _Ptr::template rebind<_Up>; };
template<class _Ptr> struct pointer_traits {
    using pointer = _Ptr;
    using element_type = typename __ptr_elem<_Ptr>::type;
    using difference_type = typename __ptr_diff<_Ptr>::type;
    template<class _Up> using rebind = typename __ptr_rebind<_Ptr, _Up>::type;
    static pointer pointer_to(conditional_t<is_void_v<element_type>, char, element_type> &__r) { return _Ptr::pointer_to(__r); }
};
template<class _Tp> struct pointer_traits<_Tp *> {
    using pointer = _Tp *;
    using element_type = _Tp;
    using difference_type = ptrdiff_t;
    template<class _Up> using rebind = _Up *;
    static constexpr pointer pointer_to(conditional_t<is_void_v<_Tp>, char, _Tp> &__r) noexcept { return __builtin_addressof(__r); }
};
template<class _Tp> constexpr _Tp *__to_address(_Tp *__p) noexcept { return __p; }
template<class _Ptr> constexpr auto __to_address(const _Ptr &__p) noexcept { return std::__to_address(__p.operator->()); }
#ifdef _CXX20
template<class _Tp> constexpr _Tp *to_address(_Tp *__p) noexcept { return __p; }
template<class _Ptr> constexpr auto to_address(const _Ptr &__p) noexcept { return std::__to_address(__p.operator->()); }
#endif

/* ------------------------------------------------------------------ allocator_traits */
template<class _Al, class _Up, class = void> struct __alloc_rebind {};
template<template<class, class...> class _Tmpl, class _Tp, class... _Args, class _Up> struct __alloc_rebind<_Tmpl<_Tp, _Args...>, _Up, void> { using type = _Tmpl<_Up, _Args...>; };
template<class _Al, class _Up, class = void> struct __alloc_other { using type = typename __alloc_rebind<_Al, _Up>::type; };
template<class _Al, class _Up> struct __alloc_other<_Al, _Up, void_t<typename _Al::template rebind<_Up>::other>> { using type = typename _Al::template rebind<_Up>::other; };
#define _CXX_ALLOC_TYPE(trait, member, otherwise) \
    template<class _Al, class = void> struct trait { using type = otherwise; }; \
    template<class _Al> struct trait<_Al, void_t<typename _Al::member>> { using type = typename _Al::member; }
_CXX_ALLOC_TYPE(__alloc_pointer, pointer, typename _Al::value_type *);
_CXX_ALLOC_TYPE(__alloc_cpointer, const_pointer, const typename _Al::value_type *);
_CXX_ALLOC_TYPE(__alloc_size, size_type, size_t);
_CXX_ALLOC_TYPE(__alloc_diff, difference_type, ptrdiff_t);
_CXX_ALLOC_TYPE(__alloc_pocca, propagate_on_container_copy_assignment, false_type);
_CXX_ALLOC_TYPE(__alloc_pocma, propagate_on_container_move_assignment, false_type);
_CXX_ALLOC_TYPE(__alloc_pocs, propagate_on_container_swap, false_type);
_CXX_ALLOC_TYPE(__alloc_equal, is_always_equal, typename is_empty<_Al>::type);
#undef _CXX_ALLOC_TYPE
template<class, class _Al, class _Tp, class... _Args> inline constexpr bool __alloc_constructs = false;
template<class _Al, class _Tp, class... _Args> inline constexpr bool __alloc_constructs<void_t<decltype(std::declval<_Al &>().construct(std::declval<_Tp *>(), std::declval<_Args>()...))>, _Al, _Tp, _Args...> = true;
template<class, class _Al, class _Tp> inline constexpr bool __alloc_destroys = false;
template<class _Al, class _Tp> inline constexpr bool __alloc_destroys<void_t<decltype(std::declval<_Al &>().destroy(std::declval<_Tp *>()))>, _Al, _Tp> = true;
template<class, class _Al> inline constexpr bool __alloc_has_max = false;
template<class _Al> inline constexpr bool __alloc_has_max<void_t<decltype(std::declval<const _Al &>().max_size())>, _Al> = true;
template<class, class _Al> inline constexpr bool __alloc_has_select = false;
template<class _Al> inline constexpr bool __alloc_has_select<void_t<decltype(std::declval<const _Al &>().select_on_container_copy_construction())>, _Al> = true;

template<class _Al> struct allocator_traits {
    using allocator_type = _Al;
    using value_type = typename _Al::value_type;
    using pointer = typename __alloc_pointer<_Al>::type;
    using const_pointer = typename __alloc_cpointer<_Al>::type;
    using void_pointer = void *;
    using const_void_pointer = const void *;
    using size_type = typename __alloc_size<_Al>::type;
    using difference_type = typename __alloc_diff<_Al>::type;
    using propagate_on_container_copy_assignment = typename __alloc_pocca<_Al>::type;
    using propagate_on_container_move_assignment = typename __alloc_pocma<_Al>::type;
    using propagate_on_container_swap = typename __alloc_pocs<_Al>::type;
    using is_always_equal = typename __alloc_equal<_Al>::type;
    template<class _Up> using rebind_alloc = typename __alloc_other<_Al, _Up>::type;
    template<class _Up> using rebind_traits = allocator_traits<rebind_alloc<_Up>>;
    [[nodiscard]] static _CXX20C pointer allocate(_Al &__a, size_type __n) { return __a.allocate(__n); }
    [[nodiscard]] static _CXX20C pointer allocate(_Al &__a, size_type __n, const void *) { return __a.allocate(__n); }
    static _CXX20C void deallocate(_Al &__a, pointer __p, size_type __n) { __a.deallocate(__p, __n); }
    template<class _Tp, class... _Args> static _CXX20C void construct(_Al &__a, _Tp *__p, _Args &&...__args)
    {
        if constexpr (__alloc_constructs<void, _Al, _Tp, _Args...>) __a.construct(__p, static_cast<_Args &&>(__args)...);
        else _CXX_CONSTRUCT(__p, static_cast<_Args &&>(__args)...);
    }
    template<class _Tp> static _CXX20C void destroy(_Al &__a, _Tp *__p)
    {
        if constexpr (__alloc_destroys<void, _Al, _Tp>) __a.destroy(__p);
        else std::destroy_at(__p);
    }
    static _CXX20C size_type max_size(const _Al &__a) noexcept
    {
        if constexpr (__alloc_has_max<void, _Al>) return __a.max_size();
        else return size_type(-1) / 2 / sizeof(value_type);
    }
    static _CXX20C _Al select_on_container_copy_construction(const _Al &__a)
    {
        if constexpr (__alloc_has_select<void, _Al>) return __a.select_on_container_copy_construction();
        else return __a;
    }
};
/* the usual allocator: all known beforehand */
template<class _Vp> struct allocator_traits<allocator<_Vp>> {
    using allocator_type = allocator<_Vp>;
    using value_type = _Vp;
    using pointer = _Vp *;
    using const_pointer = const _Vp *;
    using void_pointer = void *;
    using const_void_pointer = const void *;
    using size_type = size_t;
    using difference_type = ptrdiff_t;
    using propagate_on_container_copy_assignment = false_type;
    using propagate_on_container_move_assignment = true_type;
    using propagate_on_container_swap = false_type;
    using is_always_equal = true_type;
    template<class _Up> using rebind_alloc = allocator<_Up>;
    template<class _Up> using rebind_traits = allocator_traits<allocator<_Up>>;
    [[nodiscard]] static _CXX20C _Vp *allocate(allocator_type &__a, size_t __n) { return __a.allocate(__n); }
    [[nodiscard]] static _CXX20C _Vp *allocate(allocator_type &__a, size_t __n, const void *) { return __a.allocate(__n); }
    static _CXX20C void deallocate(allocator_type &__a, _Vp *__p, size_t __n) { __a.deallocate(__p, __n); }
    template<class _Tp, class... _Args> static _CXX20C void construct(allocator_type &, _Tp *__p, _Args &&...__args) { _CXX_CONSTRUCT(__p, static_cast<_Args &&>(__args)...); }
    template<class _Tp> static _CXX20C void destroy(allocator_type &, _Tp *__p) { std::destroy_at(__p); }
    static _CXX20C size_t max_size(const allocator_type &) noexcept { return size_t(-1) / 2 / sizeof(_Vp); }
    static _CXX20C allocator_type select_on_container_copy_construction(const allocator_type &__a) { return __a; }
};
template<class _Al, class _Tp> using __rebind_to = typename allocator_traits<_Al>::template rebind_alloc<_Tp>;
template<class _Al> inline constexpr bool __is_std_alloc = false;
template<class _Tp> inline constexpr bool __is_std_alloc<allocator<_Tp>> = true;
/* for deduction guides: this is an allocator, that is an iterator */
template<class _Al, class = void> inline constexpr bool __is_alloc_v = false;
template<class _Al> inline constexpr bool __is_alloc_v<_Al, void_t<typename _Al::value_type, decltype(std::declval<_Al &>().allocate(size_t()))>> = true;

/* ------------------------------------------------------------------ many objects.  If making one of them throws, the guard ends those that exist. */
template<class _It> class __made_guard {
    _It _M_first;
    _It *_M_cur;
public:
    _CXX20C __made_guard(_It __first, _It &__cur) : _M_first(__first), _M_cur(__builtin_addressof(__cur)) {}
    _CXX20C ~__made_guard() { if (_M_cur) for (; _M_first != *_M_cur; ++_M_first) std::destroy_at(__builtin_addressof(*_M_first)); }
    __made_guard(const __made_guard &) = delete;
    _CXX20C void __done() { _M_cur = nullptr; }
};
template<class _It> _CXX20C void __destroy(_It __first, _It __last)
{
    if constexpr (!is_trivially_destructible_v<__iter_val<_It>>) for (; __first != __last; ++__first) std::destroy_at(__builtin_addressof(*__first));
}
template<class _In, class _Out> _CXX20C _Out __make_copies(_In __first, _In __last, _Out __to)
{
    if constexpr (__bytes_ok<_In, _Out>) {
        if (!__builtin_is_constant_evaluated()) return std::__copy(__first, __last, __to);
    }
    __made_guard<_Out> __g(__to, __to);
    for (; __first != __last; ++__first, (void)++__to) _CXX_CONSTRUCT(__builtin_addressof(*__to), *__first);
    __g.__done();
    return __to;
}
template<class _Out, class _Size, class... _Args> _CXX20C _Out __make_n(_Out __to, _Size __n, const _Args &...__v)         /* no value: T() */
{
    __made_guard<_Out> __g(__to, __to);
    for (; __n > 0; --__n, (void)++__to) _CXX_CONSTRUCT(__builtin_addressof(*__to), __v...);
    __g.__done();
    return __to;
}
/* the same through an allocator of the program */
template<class _Tp, class _Al> class __made_guard_a {
    _Al &_M_a;
    _Tp *_M_first, **_M_cur;
public:
    _CXX20C __made_guard_a(_Al &__a, _Tp *__first, _Tp *&__cur) : _M_a(__a), _M_first(__first), _M_cur(&__cur) {}
    _CXX20C ~__made_guard_a() { if (_M_cur) for (; _M_first != *_M_cur; ++_M_first) allocator_traits<_Al>::destroy(_M_a, _M_first); }
    __made_guard_a(const __made_guard_a &) = delete;
    _CXX20C void __done() { _M_cur = nullptr; }
};
template<class _Tp, class _Al> _CXX20C void __destroy_a(_Tp *__first, _Tp *__last, _Al &__a)
{
    if constexpr (__is_std_alloc<_Al>) std::__destroy(__first, __last);
    else for (; __first != __last; ++__first) allocator_traits<_Al>::destroy(__a, __first);
}
template<class _In, class _Tp, class _Al> _CXX20C _Tp *__make_copies_a(_In __first, _In __last, _Tp *__to, _Al &__a)
{
    if constexpr (__is_std_alloc<_Al>) return std::__make_copies(std::__base(__first), std::__base(__last), __to);
    else {
        __made_guard_a<_Tp, _Al> __g(__a, __to, __to);
        for (; __first != __last; ++__first, (void)++__to) allocator_traits<_Al>::construct(__a, __to, *__first);
        __g.__done();
        return __to;
    }
}
template<class _Tp, class _Al, class... _Args> _CXX20C _Tp *__make_n_a(_Tp *__to, size_t __n, _Al &__a, const _Args &...__v)
{
    if constexpr (__is_std_alloc<_Al>) {
        if constexpr (is_trivially_copyable_v<_Tp> && is_scalar_v<_Tp>) {
            if (!__builtin_is_constant_evaluated()) return std::fill_n(__to, __n, _Tp(__v...));
        }
        return std::__make_n(__to, __n, __v...);
    } else {
        __made_guard_a<_Tp, _Al> __g(__a, __to, __to);
        for (; __n > 0; --__n, (void)++__to) allocator_traits<_Al>::construct(__a, __to, __v...);
        __g.__done();
        return __to;
    }
}
/* the elements of an array go to new memory (and the old ones end) */
template<class _Tp, class _Al> _CXX20C _Tp *__move_house(_Tp *__first, _Tp *__last, _Tp *__to, _Al &__a)
{
    if constexpr (__is_std_alloc<_Al> && __bytes_ok<_Tp *, _Tp *>) {
        if (!__builtin_is_constant_evaluated()) return std::__copy(__first, __last, __to);
    }
    if constexpr (is_nothrow_move_constructible_v<_Tp> || !is_copy_constructible_v<_Tp>) return std::__make_copies_a(move_iterator<_Tp *>(__first), move_iterator<_Tp *>(__last), __to, __a);
    else return std::__make_copies_a(__first, __last, __to, __a);
}

/* swap and assignment of allocators, as far as they ask for it */
template<class _Al> _CXX20C void __alloc_swap(_Al &__a, _Al &__b) { if constexpr (allocator_traits<_Al>::propagate_on_container_swap::value) std::__swap_adl(__a, __b); }
template<class _Al> _CXX20C bool __alloc_same(const _Al &__a, const _Al &__b) { if constexpr (allocator_traits<_Al>::is_always_equal::value) return true; else return __a == __b; }

/* gives memory back if the function is left by an exception */
template<class _Al> class __mem_guard {
    using _At = allocator_traits<_Al>;
    _Al &_M_a;
    typename _At::pointer _M_p;
    size_t _M_n;
public:
    _CXX20C __mem_guard(_Al &__a, size_t __n) : _M_a(__a), _M_p(__n ? _At::allocate(__a, __n) : nullptr), _M_n(__n) {}
    _CXX20C ~__mem_guard() { if (_M_p) _At::deallocate(_M_a, _M_p, _M_n); }
    __mem_guard(const __mem_guard &) = delete;
    _CXX20C typename _At::pointer __get() const { return _M_p; }
    _CXX20C typename _At::pointer __release() { typename _At::pointer __p = _M_p; _M_p = nullptr; return __p; }
};

template<class _Tp, class _Al, class = void> struct __uses_alloc : false_type {};
template<class _Tp, class _Al> struct __uses_alloc<_Tp, _Al, void_t<typename _Tp::allocator_type>> : is_convertible<_Al, typename _Tp::allocator_type> {};
template<class _Tp, class _Al> struct uses_allocator : __uses_alloc<_Tp, _Al> {};
template<class _Tp, class _Al> inline constexpr bool uses_allocator_v = uses_allocator<_Tp, _Al>::value;

}

#endif
