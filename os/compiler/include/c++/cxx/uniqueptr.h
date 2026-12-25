/* cxx/uniqueptr.h -- unique_ptr: the one owner of an object (part of <memory>) */
#ifndef _CXX_UNIQUEPTR_H
#define _CXX_UNIQUEPTR_H

#include <cxx/box.h>
#include <cxx/func.h>
#include <cxx/hash.h>
#include <cxx/move.h>
#include <iosfwd>

namespace std {

template<class _Tp> struct default_delete {
    constexpr default_delete() noexcept = default;
    template<class _Up, enable_if_t<is_convertible_v<_Up *, _Tp *>, int> = 0> _CXX23C default_delete(const default_delete<_Up> &) noexcept {}
    _CXX23C void operator()(_Tp *__p) const
    {
        static_assert(sizeof(_Tp) > 0, "unique_ptr has to delete an object of an incomplete type");
        delete __p;
    }
};
template<class _Tp> struct default_delete<_Tp[]> {
    constexpr default_delete() noexcept = default;
    template<class _Up, enable_if_t<is_convertible_v<_Up (*)[], _Tp (*)[]>, int> = 0> _CXX23C default_delete(const default_delete<_Up[]> &) noexcept {}
    template<class _Up, enable_if_t<is_convertible_v<_Up (*)[], _Tp (*)[]>, int> = 0> _CXX23C void operator()(_Up *__p) const
    {
        static_assert(sizeof(_Up) > 0, "unique_ptr has to delete an object of an incomplete type");
        delete[] __p;
    }
};

template<class _Tp, class _Dp, class = void> struct __deleter_pointer { using type = _Tp *; };
template<class _Tp, class _Dp> struct __deleter_pointer<_Tp, _Dp, void_t<typename remove_reference_t<_Dp>::pointer>> { using type = typename remove_reference_t<_Dp>::pointer; };
/* a deleter that can be made of nothing: not a pointer to a function */
template<class _Dp> using __need_default_deleter = enable_if_t<!is_pointer_v<_Dp> && is_default_constructible_v<_Dp>, int>;

/* what the forms for one object and for an array have in common */
template<class _Ptr, class _Dp> class __unique_base : __box<_Dp> {
    _Ptr _M_p;
protected:
    constexpr __unique_base(_Ptr __p) noexcept : __box<_Dp>(), _M_p(__p) {}
    template<class _De> _CXX23C __unique_base(_Ptr __p, _De &&__d) noexcept : __box<_Dp>(static_cast<_De &&>(__d)), _M_p(__p) {}
    __unique_base(const __unique_base &) = delete;
    __unique_base &operator=(const __unique_base &) = delete;
    _CXX23C ~__unique_base() { if (_M_p) get_deleter()(static_cast<_Ptr &&>(_M_p)); }
public:
    using pointer = _Ptr;
    using deleter_type = _Dp;
    _CXX23C _Ptr get() const noexcept { return _M_p; }
    _CXX23C remove_reference_t<_Dp> &get_deleter() noexcept { return this->__get(); }
    _CXX23C const remove_reference_t<_Dp> &get_deleter() const noexcept { return this->__get(); }
    _CXX23C explicit operator bool() const noexcept { return _M_p ? true : false; }
    _CXX23C _Ptr release() noexcept { _Ptr __p = _M_p; _M_p = _Ptr(); return __p; }
    _CXX23C void reset(_Ptr __p = _Ptr()) noexcept
    {
        _Ptr __old = _M_p;
        _M_p = __p;
        if (__old) get_deleter()(static_cast<_Ptr &&>(__old));
    }
protected:
    _CXX23C void _M_swap(__unique_base &__u) noexcept { std::__swap_adl(_M_p, __u._M_p); std::__swap_adl(this->__get(), __u.__get()); }
};
/* a reference as the deleter: __box holds it as a pointer would */
template<class _Dp, int _Nr> struct __box<_Dp &, _Nr, false> {
    _Dp &_M_v;
    constexpr explicit __box(_Dp &__d) : _M_v(__d) {}
    constexpr _Dp &__get() const noexcept { return _M_v; }
};

#define _CXX_UNIQUE_MEMBERS \
    template<class _De = _Dp, __need_default_deleter<_De> = 0> constexpr unique_ptr() noexcept : _Base(pointer()) {} \
    template<class _De = _Dp, __need_default_deleter<_De> = 0> constexpr unique_ptr(nullptr_t) noexcept : _Base(pointer()) {} \
    _CXX23C unique_ptr(unique_ptr &&__u) noexcept : _Base(__u.release(), static_cast<_Dp &&>(__u.get_deleter())) {} \
    unique_ptr(const unique_ptr &) = delete; \
    ~unique_ptr() = default; \
    unique_ptr &operator=(const unique_ptr &) = delete; \
    _CXX23C unique_ptr &operator=(unique_ptr &&__u) noexcept { this->reset(__u.release()); this->get_deleter() = static_cast<_Dp &&>(__u.get_deleter()); return *this; } \
    _CXX23C unique_ptr &operator=(nullptr_t) noexcept { this->reset(); return *this; } \
    _CXX23C void swap(unique_ptr &__u) noexcept { this->_M_swap(__u); }

template<class _Tp, class _Dp = default_delete<_Tp>> class unique_ptr : public __unique_base<typename __deleter_pointer<_Tp, _Dp>::type, _Dp> {
    using _Base = __unique_base<typename __deleter_pointer<_Tp, _Dp>::type, _Dp>;
    template<class _Up, class _Ep> using __from = enable_if_t<!is_array_v<_Up> && is_convertible_v<typename unique_ptr<_Up, _Ep>::pointer, typename _Base::pointer>, int>;
public:
    using pointer = typename _Base::pointer;
    using element_type = _Tp;
    _CXX_UNIQUE_MEMBERS
    template<class _De = _Dp, __need_default_deleter<_De> = 0> _CXX23C explicit unique_ptr(pointer __p) noexcept : _Base(__p) {}
    template<class _De = _Dp, enable_if_t<is_copy_constructible_v<_De>, int> = 0> _CXX23C unique_ptr(pointer __p, const __same_type_t<_De> &__d) noexcept : _Base(__p, __d) {}
    template<class _De = _Dp, enable_if_t<!is_lvalue_reference_v<_De> && is_move_constructible_v<_De>, int> = 0> _CXX23C unique_ptr(pointer __p, __same_type_t<_De> &&__d) noexcept : _Base(__p, static_cast<_De &&>(__d)) {}
    template<class _De = _Dp, enable_if_t<is_lvalue_reference_v<_De>, int> = 0> unique_ptr(pointer, remove_reference_t<__same_type_t<_De>> &&) = delete;
    template<class _Up, class _Ep, __from<_Up, _Ep> = 0, enable_if_t<is_reference_v<_Dp> ? is_same_v<_Dp, _Ep> : is_convertible_v<_Ep, _Dp>, int> = 0> _CXX23C unique_ptr(unique_ptr<_Up, _Ep> &&__u) noexcept : _Base(__u.release(), static_cast<_Ep &&>(__u.get_deleter())) {}
    template<class _Up, class _Ep, __from<_Up, _Ep> = 0, enable_if_t<is_assignable_v<_Dp &, _Ep>, int> = 0> _CXX23C unique_ptr &operator=(unique_ptr<_Up, _Ep> &&__u) noexcept { this->reset(__u.release()); this->get_deleter() = static_cast<_Ep &&>(__u.get_deleter()); return *this; }
    _CXX23C add_lvalue_reference_t<_Tp> operator*() const noexcept(noexcept(*std::declval<pointer>())) { return *this->get(); }
    _CXX23C pointer operator->() const noexcept { return this->get(); }
};
template<class _Tp, class _Dp> class unique_ptr<_Tp[], _Dp> : public __unique_base<typename __deleter_pointer<_Tp, _Dp>::type, _Dp> {
    using _Base = __unique_base<typename __deleter_pointer<_Tp, _Dp>::type, _Dp>;
    /* only what points to elements of exactly this type (or to less const ones) */
    template<class _Up> using __fits = enable_if_t<is_same_v<_Up, typename _Base::pointer> || is_same_v<_Up, nullptr_t> || (is_same_v<typename _Base::pointer, _Tp *> && is_pointer_v<_Up> && is_convertible_v<remove_pointer_t<_Up> (*)[], _Tp (*)[]>), int>;
public:
    using pointer = typename _Base::pointer;
    using element_type = _Tp;
    _CXX_UNIQUE_MEMBERS
    template<class _Up, class _De = _Dp, __need_default_deleter<_De> = 0, __fits<_Up> = 0> _CXX23C explicit unique_ptr(_Up __p) noexcept : _Base(__p) {}
    template<class _Up, class _De = _Dp, __fits<_Up> = 0, enable_if_t<is_copy_constructible_v<_De>, int> = 0> _CXX23C unique_ptr(_Up __p, const __same_type_t<_De> &__d) noexcept : _Base(__p, __d) {}
    template<class _Up, class _De = _Dp, __fits<_Up> = 0, enable_if_t<!is_lvalue_reference_v<_De> && is_move_constructible_v<_De>, int> = 0> _CXX23C unique_ptr(_Up __p, __same_type_t<_De> &&__d) noexcept : _Base(__p, static_cast<_De &&>(__d)) {}
    template<class _Up, class _Ep, enable_if_t<is_array_v<_Up> && is_same_v<pointer, _Tp *> && is_convertible_v<typename unique_ptr<_Up, _Ep>::element_type (*)[], _Tp (*)[]> && is_convertible_v<_Ep, _Dp>, int> = 0> _CXX23C unique_ptr(unique_ptr<_Up, _Ep> &&__u) noexcept : _Base(__u.release(), static_cast<_Ep &&>(__u.get_deleter())) {}
    template<class _Up, class _Ep, enable_if_t<is_array_v<_Up> && is_same_v<pointer, _Tp *> && is_convertible_v<typename unique_ptr<_Up, _Ep>::element_type (*)[], _Tp (*)[]> && is_assignable_v<_Dp &, _Ep>, int> = 0> _CXX23C unique_ptr &operator=(unique_ptr<_Up, _Ep> &&__u) noexcept { this->reset(__u.release()); this->get_deleter() = static_cast<_Ep &&>(__u.get_deleter()); return *this; }
    _CXX23C _Tp &operator[](size_t __i) const { return this->get()[__i]; }
};
#undef _CXX_UNIQUE_MEMBERS

template<class _Tp, class... _Args, enable_if_t<!is_array_v<_Tp>, int> = 0> _CXX23C unique_ptr<_Tp> make_unique(_Args &&...__args) { return unique_ptr<_Tp>(new _Tp(static_cast<_Args &&>(__args)...)); }
template<class _Tp, enable_if_t<__is_open_array<_Tp>, int> = 0> _CXX23C unique_ptr<_Tp> make_unique(size_t __n) { return unique_ptr<_Tp>(new remove_extent_t<_Tp>[__n]()); }
template<class _Tp, class... _Args, enable_if_t<is_array_v<_Tp> && !__is_open_array<_Tp>, int> = 0> void make_unique(_Args &&...) = delete;
#ifdef _CXX20
template<class _Tp, enable_if_t<!is_array_v<_Tp>, int> = 0> _CXX23C unique_ptr<_Tp> make_unique_for_overwrite() { return unique_ptr<_Tp>(new _Tp); }
template<class _Tp, enable_if_t<__is_open_array<_Tp>, int> = 0> _CXX23C unique_ptr<_Tp> make_unique_for_overwrite(size_t __n) { return unique_ptr<_Tp>(new remove_extent_t<_Tp>[__n]); }
#endif

template<class _Tp, class _Dp, enable_if_t<is_swappable_v<_Dp>, int> = 0> _CXX23C void swap(unique_ptr<_Tp, _Dp> &__a, unique_ptr<_Tp, _Dp> &__b) noexcept { __a.swap(__b); }
template<class _T1, class _D1, class _T2, class _D2> _CXX23C bool operator==(const unique_ptr<_T1, _D1> &__a, const unique_ptr<_T2, _D2> &__b) { return __a.get() == __b.get(); }
template<class _Tp, class _Dp> _CXX23C bool operator==(const unique_ptr<_Tp, _Dp> &__a, nullptr_t) noexcept { return !__a; }
#ifdef _CXX_SPACESHIP
template<class _T1, class _D1, class _T2, class _D2> _CXX23C auto operator<=>(const unique_ptr<_T1, _D1> &__a, const unique_ptr<_T2, _D2> &__b) { return compare_three_way()(__a.get(), __b.get()); }
template<class _Tp, class _Dp> _CXX23C auto operator<=>(const unique_ptr<_Tp, _Dp> &__a, nullptr_t) { return compare_three_way()(__a.get(), static_cast<typename unique_ptr<_Tp, _Dp>::pointer>(nullptr)); }
#else
template<class _Tp, class _Dp> bool operator==(nullptr_t, const unique_ptr<_Tp, _Dp> &__a) noexcept { return !__a; }
template<class _Tp, class _Dp> bool operator!=(const unique_ptr<_Tp, _Dp> &__a, nullptr_t) noexcept { return bool(__a); }
template<class _Tp, class _Dp> bool operator!=(nullptr_t, const unique_ptr<_Tp, _Dp> &__a) noexcept { return bool(__a); }
template<class _T1, class _D1, class _T2, class _D2> bool operator!=(const unique_ptr<_T1, _D1> &__a, const unique_ptr<_T2, _D2> &__b) { return __a.get() != __b.get(); }
template<class _T1, class _D1, class _T2, class _D2> bool operator<(const unique_ptr<_T1, _D1> &__a, const unique_ptr<_T2, _D2> &__b) { return less<common_type_t<typename unique_ptr<_T1, _D1>::pointer, typename unique_ptr<_T2, _D2>::pointer>>()(__a.get(), __b.get()); }
template<class _T1, class _D1, class _T2, class _D2> bool operator>(const unique_ptr<_T1, _D1> &__a, const unique_ptr<_T2, _D2> &__b) { return __b < __a; }
template<class _T1, class _D1, class _T2, class _D2> bool operator<=(const unique_ptr<_T1, _D1> &__a, const unique_ptr<_T2, _D2> &__b) { return !(__b < __a); }
template<class _T1, class _D1, class _T2, class _D2> bool operator>=(const unique_ptr<_T1, _D1> &__a, const unique_ptr<_T2, _D2> &__b) { return !(__a < __b); }
#endif
#ifdef _CXX20
template<class _Cp, class _Tr, class _Tp, class _Dp> auto operator<<(basic_ostream<_Cp, _Tr> &__o, const unique_ptr<_Tp, _Dp> &__p) -> decltype(__o << __p.get()) { return __o << __p.get(); }
#endif
template<class _Tp, class _Dp> struct hash<unique_ptr<_Tp, _Dp>> { size_t operator()(const unique_ptr<_Tp, _Dp> &__p) const { return hash<typename unique_ptr<_Tp, _Dp>::pointer>()(__p.get()); } };

}

#endif
