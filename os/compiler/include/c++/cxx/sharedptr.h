/* cxx/sharedptr.h -- shared_ptr, weak_ptr: several owners, the last one ends the object (part of <memory>) */
#ifndef _CXX_SHAREDPTR_H
#define _CXX_SHAREDPTR_H

#include <cxx/alloc.h>
#include <cxx/box.h>
#include <cxx/exc.h>
#include <cxx/refwrap.h>
#include <cxx/uniqueptr.h>
#include <typeinfo>

namespace std {

class bad_weak_ptr : public exception {
public:
    ~bad_weak_ptr() noexcept override;
    const char *what() const noexcept override;
};

/* the counters of an object.  All owners together count as one weak user, so the counters live as long as anybody knows them. */
class __counters {
    long _M_use, _M_weak;
protected:
    virtual ~__counters();
public:
    __counters() noexcept : _M_use(1), _M_weak(1) {}
    __counters(const __counters &) = delete;
    __counters &operator=(const __counters &) = delete;
    virtual void __end_object() noexcept = 0;
    virtual void __end_self() noexcept = 0;
    virtual void *__deleter(const type_info &) noexcept;
    void __share() noexcept { __atomic_fetch_add(&_M_use, 1, __ATOMIC_RELAXED); }
    void __watch() noexcept { __atomic_fetch_add(&_M_weak, 1, __ATOMIC_RELAXED); }
    bool __share_if_alive() noexcept;                        /* in the runtime, as the next two */
    void __leave() noexcept;
    void __unwatch() noexcept;
    long __users() const noexcept { return __atomic_load_n(&_M_use, __ATOMIC_RELAXED); }
};
template<class _Ptr, class _Dp, class _Al> class __counters_ptr final : public __counters, __box<_Dp, 0>, __box<_Al, 1> {
    _Ptr _M_p;
public:
    __counters_ptr(_Ptr __p, _Dp &__d, const _Al &__a) : __box<_Dp, 0>(static_cast<_Dp &&>(__d)), __box<_Al, 1>(__a), _M_p(__p) {}
    void __end_object() noexcept override { __box<_Dp, 0>::__get()(_M_p); }
    void __end_self() noexcept override
    {
        using _Sal = __rebind_to<_Al, __counters_ptr>;
        _Sal __a(__box<_Al, 1>::__get());
        this->~__counters_ptr();
        allocator_traits<_Sal>::deallocate(__a, this, 1);
    }
    void *__deleter(const type_info &__t) noexcept override
    {
#ifdef _CXX_RTTI
        if (__t == typeid(_Dp)) return const_cast<remove_cv_t<_Dp> *>(__builtin_addressof(__box<_Dp, 0>::__get()));
#endif
        (void)__t;
        return nullptr;
    }
};
/* the object together with its counters */
template<class _Tp, class _Al> class __counters_obj final : public __counters, __box<_Al, 1> {
    union { remove_cv_t<_Tp> _M_v; };
public:
    template<class... _Args> explicit __counters_obj(const _Al &__a, _Args &&...__args) : __box<_Al, 1>(__a) { __rebind_to<_Al, remove_cv_t<_Tp>> __b(__a); allocator_traits<decltype(__b)>::construct(__b, __at(), static_cast<_Args &&>(__args)...); }
    explicit __counters_obj(const _Al &__a, __counters *) : __box<_Al, 1>(__a) { ::new (static_cast<void *>(__at())) remove_cv_t<_Tp>; }
    ~__counters_obj() {}
    remove_cv_t<_Tp> *__at() noexcept { return __builtin_addressof(_M_v); }
    void __end_object() noexcept override { __rebind_to<_Al, remove_cv_t<_Tp>> __b(__box<_Al, 1>::__get()); allocator_traits<decltype(__b)>::destroy(__b, __at()); }
    void __end_self() noexcept override
    {
        using _Sal = __rebind_to<_Al, __counters_obj>;
        _Sal __a(__box<_Al, 1>::__get());
        this->~__counters_obj();
        allocator_traits<_Sal>::deallocate(__a, this, 1);
    }
};
template<class _Dp> struct __delete_array { template<class _Tp> void operator()(_Tp *__p) const { delete[] __p; } };

template<class _Tp> class shared_ptr;
template<class _Tp> class weak_ptr;
template<class _Tp> class enable_shared_from_this;
/* may a shared_ptr<_Tp> take over a _Yp *, may it share with a shared_ptr<_Yp>? */
template<class _Yp, class _Tp> inline constexpr bool __sp_takes = is_convertible_v<_Yp *, _Tp *>;
template<class _Yp, class _Tp> inline constexpr bool __sp_takes<_Yp, _Tp[]> = is_convertible_v<_Yp (*)[], _Tp (*)[]>;
template<class _Yp, class _Tp, size_t _Np> inline constexpr bool __sp_takes<_Yp, _Tp[_Np]> = is_convertible_v<_Yp (*)[_Np], _Tp (*)[_Np]>;
template<class _Yp, class _Tp> inline constexpr bool __sp_shares = is_convertible_v<_Yp *, _Tp *>;
template<class _Up, class _Tp> inline constexpr bool __sp_shares<_Up[], _Tp[]> = is_convertible_v<_Up (*)[], _Tp (*)[]>;
template<class _Up, size_t _Np, class _Tp> inline constexpr bool __sp_shares<_Up[_Np], _Tp[]> = is_convertible_v<_Up (*)[], _Tp (*)[]>;

/* an object that can give out shared_ptrs to itself: the first owner tells it */
template<class _Yp, class _Tp> void __sp_tell(const shared_ptr<_Yp> *__p, const enable_shared_from_this<_Tp> *__e) noexcept;
inline void __sp_tell(const volatile void *, const volatile void *) noexcept {}

template<class _Tp> class shared_ptr {
public:
    using element_type = remove_extent_t<_Tp>;
    using weak_type = weak_ptr<_Tp>;
private:
    element_type *_M_p;
    __counters *_M_c;
    template<class> friend class shared_ptr;
    template<class> friend class weak_ptr;
    template<class _Yp> void _M_told(_Yp *__p) noexcept { if constexpr (!is_array_v<_Tp>) if (__p) std::__sp_tell(this, __p); }
    template<class _Ptr, class _Dp, class _Al> static __counters *_S_count(_Ptr __p, _Dp &__d, const _Al &__a)
    {
        using _Cp = __counters_ptr<_Ptr, _Dp, _Al>;
        using _Sal = __rebind_to<_Al, _Cp>;
        _Sal __s(__a);
        _CXX_TRY {
            __mem_guard<_Sal> __m(__s, 1);
            _Cp *__c = ::new (static_cast<void *>(std::__to_address(__m.__get()))) _Cp(__p, __d, __a);
            __m.__release();
            return __c;
        } _CXX_CATCH_ALL { __d(__p); _CXX_RETHROW; }
#ifndef _CXX_EXCEPTIONS
        return nullptr;
#endif
    }
public:
    constexpr shared_ptr() noexcept : _M_p(nullptr), _M_c(nullptr) {}
    constexpr shared_ptr(nullptr_t) noexcept : _M_p(nullptr), _M_c(nullptr) {}
    template<class _Yp, enable_if_t<__sp_takes<_Yp, _Tp>, int> = 0> explicit shared_ptr(_Yp *__p) : _M_p(__p)
    {
        static_assert(sizeof(_Yp) > 0, "shared_ptr has to delete an object of an incomplete type");
        conditional_t<is_array_v<_Tp>, default_delete<_Yp[]>, default_delete<_Yp>> __d;
        _M_c = _S_count(__p, __d, allocator<void>());
        _M_told(__p);
    }
    template<class _Yp, class _Dp, enable_if_t<__sp_takes<_Yp, _Tp> && is_invocable_v<_Dp &, _Yp *&>, int> = 0> shared_ptr(_Yp *__p, _Dp __d) : _M_p(__p), _M_c(_S_count(__p, __d, allocator<void>())) { _M_told(__p); }
    template<class _Yp, class _Dp, class _Al, enable_if_t<__sp_takes<_Yp, _Tp> && is_invocable_v<_Dp &, _Yp *&>, int> = 0> shared_ptr(_Yp *__p, _Dp __d, _Al __a) : _M_p(__p), _M_c(_S_count(__p, __d, __a)) { _M_told(__p); }
    template<class _Dp> shared_ptr(nullptr_t __p, _Dp __d) : _M_p(nullptr), _M_c(_S_count(__p, __d, allocator<void>())) {}
    template<class _Dp, class _Al> shared_ptr(nullptr_t __p, _Dp __d, _Al __a) : _M_p(nullptr), _M_c(_S_count(__p, __d, __a)) {}
    /* an owner of __s's object that points to something else, mostly a part of it */
    template<class _Yp> shared_ptr(const shared_ptr<_Yp> &__s, element_type *__p) noexcept : _M_p(__p), _M_c(__s._M_c) { if (_M_c) _M_c->__share(); }
    template<class _Yp> shared_ptr(shared_ptr<_Yp> &&__s, element_type *__p) noexcept : _M_p(__p), _M_c(__s._M_c) { __s._M_p = nullptr; __s._M_c = nullptr; }
    shared_ptr(const shared_ptr &__s) noexcept : _M_p(__s._M_p), _M_c(__s._M_c) { if (_M_c) _M_c->__share(); }
    shared_ptr(shared_ptr &&__s) noexcept : _M_p(__s._M_p), _M_c(__s._M_c) { __s._M_p = nullptr; __s._M_c = nullptr; }
    template<class _Yp, enable_if_t<__sp_shares<_Yp, _Tp>, int> = 0> shared_ptr(const shared_ptr<_Yp> &__s) noexcept : _M_p(__s._M_p), _M_c(__s._M_c) { if (_M_c) _M_c->__share(); }
    template<class _Yp, enable_if_t<__sp_shares<_Yp, _Tp>, int> = 0> shared_ptr(shared_ptr<_Yp> &&__s) noexcept : _M_p(__s._M_p), _M_c(__s._M_c) { __s._M_p = nullptr; __s._M_c = nullptr; }
    template<class _Yp, enable_if_t<__sp_shares<_Yp, _Tp>, int> = 0> explicit shared_ptr(const weak_ptr<_Yp> &__w) : _M_p(nullptr), _M_c(__w._M_c)
    {
        if (!_M_c || !_M_c->__share_if_alive()) std::__throw_bad_weak_ptr();
        _M_p = __w._M_p;
    }
    template<class _Yp, class _Dp, enable_if_t<__sp_shares<_Yp, _Tp> && is_convertible_v<typename unique_ptr<_Yp, _Dp>::pointer, element_type *>, int> = 0> shared_ptr(unique_ptr<_Yp, _Dp> &&__u) : _M_p(__u.get()), _M_c(nullptr)
    {
        if (!__u) return;
        const auto __p = __u.get();
        using _Dd = conditional_t<is_reference_v<_Dp>, reference_wrapper<remove_reference_t<_Dp>>, _Dp>;
        using _Cp = __counters_ptr<typename unique_ptr<_Yp, _Dp>::pointer, _Dd, allocator<void>>;
        _Dd __d(static_cast<_Dp &&>(__u.get_deleter()));
        allocator<_Cp> __s;
        __mem_guard<allocator<_Cp>> __m(__s, 1);
        _M_c = ::new (static_cast<void *>(__m.__get())) _Cp(__p, __d, allocator<void>());
        __m.__release();
        __u.release();
        _M_told(std::__to_address(__p));
    }
    ~shared_ptr() { if (_M_c) _M_c->__leave(); }
    shared_ptr &operator=(const shared_ptr &__s) noexcept { shared_ptr(__s).swap(*this); return *this; }
    shared_ptr &operator=(shared_ptr &&__s) noexcept { shared_ptr(static_cast<shared_ptr &&>(__s)).swap(*this); return *this; }
    template<class _Yp, enable_if_t<__sp_shares<_Yp, _Tp>, int> = 0> shared_ptr &operator=(const shared_ptr<_Yp> &__s) noexcept { shared_ptr(__s).swap(*this); return *this; }
    template<class _Yp, enable_if_t<__sp_shares<_Yp, _Tp>, int> = 0> shared_ptr &operator=(shared_ptr<_Yp> &&__s) noexcept { shared_ptr(static_cast<shared_ptr<_Yp> &&>(__s)).swap(*this); return *this; }
    template<class _Yp, class _Dp, enable_if_t<is_constructible_v<shared_ptr, unique_ptr<_Yp, _Dp>>, int> = 0> shared_ptr &operator=(unique_ptr<_Yp, _Dp> &&__u) { shared_ptr(static_cast<unique_ptr<_Yp, _Dp> &&>(__u)).swap(*this); return *this; }

    void swap(shared_ptr &__s) noexcept { element_type *__p = _M_p; __counters *__c = _M_c; _M_p = __s._M_p; _M_c = __s._M_c; __s._M_p = __p; __s._M_c = __c; }
    void reset() noexcept { shared_ptr().swap(*this); }
    template<class _Yp, enable_if_t<__sp_takes<_Yp, _Tp>, int> = 0> void reset(_Yp *__p) { shared_ptr(__p).swap(*this); }
    template<class _Yp, class _Dp, enable_if_t<__sp_takes<_Yp, _Tp>, int> = 0> void reset(_Yp *__p, _Dp __d) { shared_ptr(__p, static_cast<_Dp &&>(__d)).swap(*this); }
    template<class _Yp, class _Dp, class _Al, enable_if_t<__sp_takes<_Yp, _Tp>, int> = 0> void reset(_Yp *__p, _Dp __d, _Al __a) { shared_ptr(__p, static_cast<_Dp &&>(__d), __a).swap(*this); }
    element_type *get() const noexcept { return _M_p; }
    template<class _Tq = _Tp, enable_if_t<!is_array_v<_Tq> && !is_void_v<_Tq>, int> = 0> _Tq &operator*() const noexcept { return *_M_p; }
    element_type *operator->() const noexcept { return _M_p; }
    template<class _Tq = _Tp, enable_if_t<is_array_v<_Tq>, int> = 0> remove_extent_t<_Tq> &operator[](ptrdiff_t __i) const { return _M_p[__i]; }
    explicit operator bool() const noexcept { return _M_p != nullptr; }
    long use_count() const noexcept { return _M_c ? _M_c->__users() : 0; }
#ifndef _CXX20
    bool unique() const noexcept { return use_count() == 1; }
#endif
    template<class _Yp> bool owner_before(const shared_ptr<_Yp> &__s) const noexcept { return less<__counters *>()(_M_c, __s._M_c); }
    template<class _Yp> bool owner_before(const weak_ptr<_Yp> &__s) const noexcept { return less<__counters *>()(_M_c, __s._M_c); }

    /* for the library: an object whose counters exist already; and a look at them */
    struct __made {};
    shared_ptr(__made, element_type *__p, __counters *__c) noexcept : _M_p(__p), _M_c(__c) { _M_told(__p); }
    __counters *__count() const noexcept { return _M_c; }
};

template<class _Tp> class weak_ptr {
public:
    using element_type = remove_extent_t<_Tp>;
private:
    element_type *_M_p;
    __counters *_M_c;
    template<class> friend class shared_ptr;
    template<class> friend class weak_ptr;
public:
    constexpr weak_ptr() noexcept : _M_p(nullptr), _M_c(nullptr) {}
    weak_ptr(const weak_ptr &__w) noexcept : _M_p(__w._M_p), _M_c(__w._M_c) { if (_M_c) _M_c->__watch(); }
    weak_ptr(weak_ptr &&__w) noexcept : _M_p(__w._M_p), _M_c(__w._M_c) { __w._M_p = nullptr; __w._M_c = nullptr; }
    template<class _Yp, enable_if_t<__sp_shares<_Yp, _Tp>, int> = 0> weak_ptr(const shared_ptr<_Yp> &__s) noexcept : _M_p(__s._M_p), _M_c(__s._M_c) { if (_M_c) _M_c->__watch(); }
    /* the conversion may look into the object (a virtual base class): it has to be there still */
    template<class _Yp, enable_if_t<__sp_shares<_Yp, _Tp>, int> = 0> weak_ptr(const weak_ptr<_Yp> &__w) noexcept : _M_p(__w.lock().get()), _M_c(__w._M_c) { if (_M_c) _M_c->__watch(); }
    template<class _Yp, enable_if_t<__sp_shares<_Yp, _Tp>, int> = 0> weak_ptr(weak_ptr<_Yp> &&__w) noexcept : _M_p(__w.lock().get()), _M_c(__w._M_c) { __w._M_p = nullptr; __w._M_c = nullptr; }
    ~weak_ptr() { if (_M_c) _M_c->__unwatch(); }
    weak_ptr &operator=(const weak_ptr &__w) noexcept { weak_ptr(__w).swap(*this); return *this; }
    weak_ptr &operator=(weak_ptr &&__w) noexcept { weak_ptr(static_cast<weak_ptr &&>(__w)).swap(*this); return *this; }
    template<class _Yp, enable_if_t<__sp_shares<_Yp, _Tp>, int> = 0> weak_ptr &operator=(const weak_ptr<_Yp> &__w) noexcept { weak_ptr(__w).swap(*this); return *this; }
    template<class _Yp, enable_if_t<__sp_shares<_Yp, _Tp>, int> = 0> weak_ptr &operator=(weak_ptr<_Yp> &&__w) noexcept { weak_ptr(static_cast<weak_ptr<_Yp> &&>(__w)).swap(*this); return *this; }
    template<class _Yp, enable_if_t<__sp_shares<_Yp, _Tp>, int> = 0> weak_ptr &operator=(const shared_ptr<_Yp> &__s) noexcept { weak_ptr(__s).swap(*this); return *this; }
    void swap(weak_ptr &__w) noexcept { element_type *__p = _M_p; __counters *__c = _M_c; _M_p = __w._M_p; _M_c = __w._M_c; __w._M_p = __p; __w._M_c = __c; }
    void reset() noexcept { weak_ptr().swap(*this); }
    long use_count() const noexcept { return _M_c ? _M_c->__users() : 0; }
    bool expired() const noexcept { return use_count() == 0; }
    shared_ptr<_Tp> lock() const noexcept
    {
        shared_ptr<_Tp> __s;
        if (_M_c && _M_c->__share_if_alive()) { __s._M_p = _M_p; __s._M_c = _M_c; }
        return __s;
    }
    template<class _Yp> bool owner_before(const shared_ptr<_Yp> &__s) const noexcept { return less<__counters *>()(_M_c, __s._M_c); }
    template<class _Yp> bool owner_before(const weak_ptr<_Yp> &__s) const noexcept { return less<__counters *>()(_M_c, __s._M_c); }
};
template<class _Tp> shared_ptr(weak_ptr<_Tp>) -> shared_ptr<_Tp>;
template<class _Tp, class _Dp> shared_ptr(unique_ptr<_Tp, _Dp>) -> shared_ptr<_Tp>;
template<class _Tp> weak_ptr(shared_ptr<_Tp>) -> weak_ptr<_Tp>;

template<class _Tp> class enable_shared_from_this {
    mutable weak_ptr<_Tp> _M_self;
    template<class _Yp, class _Tq> friend void __sp_tell(const shared_ptr<_Yp> *, const enable_shared_from_this<_Tq> *) noexcept;
protected:
    constexpr enable_shared_from_this() noexcept {}
    enable_shared_from_this(const enable_shared_from_this &) noexcept {}
    enable_shared_from_this &operator=(const enable_shared_from_this &) noexcept { return *this; }
    ~enable_shared_from_this() {}
public:
    shared_ptr<_Tp> shared_from_this() { return shared_ptr<_Tp>(_M_self); }
    shared_ptr<const _Tp> shared_from_this() const { return shared_ptr<const _Tp>(_M_self); }
    weak_ptr<_Tp> weak_from_this() noexcept { return _M_self; }
    weak_ptr<const _Tp> weak_from_this() const noexcept { return _M_self; }
};
template<class _Yp, class _Tp> void __sp_tell(const shared_ptr<_Yp> *__p, const enable_shared_from_this<_Tp> *__e) noexcept
{
    if (__e && __e->_M_self.expired()) __e->_M_self = shared_ptr<_Tp>(*__p, const_cast<_Tp *>(static_cast<const _Tp *>(__e)));
}

template<class _Tp, class _Al, class... _Args, enable_if_t<!is_array_v<_Tp>, int> = 0> shared_ptr<_Tp> allocate_shared(const _Al &__a, _Args &&...__args)
{
    using _Cp = __counters_obj<_Tp, _Al>;
    using _Sal = __rebind_to<_Al, _Cp>;
    _Sal __s(__a);
    __mem_guard<_Sal> __m(__s, 1);
    _Cp *__c = ::new (static_cast<void *>(std::__to_address(__m.__get()))) _Cp(__a, static_cast<_Args &&>(__args)...);
    __m.__release();
    return shared_ptr<_Tp>(typename shared_ptr<_Tp>::__made(), __c->__at(), __c);
}
template<class _Tp, class... _Args, enable_if_t<!is_array_v<_Tp>, int> = 0> shared_ptr<_Tp> make_shared(_Args &&...__args) { return std::allocate_shared<_Tp>(allocator<void>(), static_cast<_Args &&>(__args)...); }
#ifdef _CXX20
template<class _Tp, enable_if_t<!is_array_v<_Tp>, int> = 0> shared_ptr<_Tp> make_shared_for_overwrite() { return std::allocate_shared<_Tp>(allocator<void>(), static_cast<__counters *>(nullptr)); }
/* arrays: the elements have a block of their own */
template<class _Tp, enable_if_t<__is_open_array<_Tp>, int> = 0> shared_ptr<_Tp> make_shared(size_t __n) { return shared_ptr<_Tp>(new remove_cv_t<remove_extent_t<_Tp>>[__n]()); }
template<class _Tp, enable_if_t<__is_open_array<_Tp>, int> = 0> shared_ptr<_Tp> make_shared(size_t __n, const remove_extent_t<_Tp> &__v)
{
    shared_ptr<_Tp> __p(new remove_cv_t<remove_extent_t<_Tp>>[__n]);
    for (size_t __i = 0; __i < __n; ++__i) const_cast<remove_cv_t<remove_extent_t<_Tp>> &>(__p[__i]) = __v;
    return __p;
}
template<class _Tp, enable_if_t<is_array_v<_Tp> && !__is_open_array<_Tp>, int> = 0> shared_ptr<_Tp> make_shared() { return shared_ptr<_Tp>(new remove_cv_t<remove_extent_t<_Tp>>[extent_v<_Tp>]()); }
template<class _Tp, enable_if_t<is_array_v<_Tp> && !__is_open_array<_Tp>, int> = 0> shared_ptr<_Tp> make_shared(const remove_extent_t<_Tp> &__v)
{
    shared_ptr<_Tp> __p(new remove_cv_t<remove_extent_t<_Tp>>[extent_v<_Tp>]);
    for (size_t __i = 0; __i < extent_v<_Tp>; ++__i) const_cast<remove_cv_t<remove_extent_t<_Tp>> &>(__p[__i]) = __v;
    return __p;
}
template<class _Tp, enable_if_t<__is_open_array<_Tp>, int> = 0> shared_ptr<_Tp> make_shared_for_overwrite(size_t __n) { return shared_ptr<_Tp>(new remove_cv_t<remove_extent_t<_Tp>>[__n]); }
#endif

template<class _Tp, class _Yp> shared_ptr<_Tp> static_pointer_cast(const shared_ptr<_Yp> &__s) noexcept { return shared_ptr<_Tp>(__s, static_cast<typename shared_ptr<_Tp>::element_type *>(__s.get())); }
template<class _Tp, class _Yp> shared_ptr<_Tp> const_pointer_cast(const shared_ptr<_Yp> &__s) noexcept { return shared_ptr<_Tp>(__s, const_cast<typename shared_ptr<_Tp>::element_type *>(__s.get())); }
template<class _Tp, class _Yp> shared_ptr<_Tp> reinterpret_pointer_cast(const shared_ptr<_Yp> &__s) noexcept { return shared_ptr<_Tp>(__s, reinterpret_cast<typename shared_ptr<_Tp>::element_type *>(__s.get())); }
#ifdef _CXX_RTTI
template<class _Tp, class _Yp> shared_ptr<_Tp> dynamic_pointer_cast(const shared_ptr<_Yp> &__s) noexcept { if (auto *__p = dynamic_cast<typename shared_ptr<_Tp>::element_type *>(__s.get())) return shared_ptr<_Tp>(__s, __p); return shared_ptr<_Tp>(); }
template<class _Dp, class _Tp> _Dp *get_deleter(const shared_ptr<_Tp> &__s) noexcept { return __s.__count() ? static_cast<_Dp *>(__s.__count()->__deleter(typeid(_Dp))) : nullptr; }
#endif

template<class _Tp, class _Up> bool operator==(const shared_ptr<_Tp> &__a, const shared_ptr<_Up> &__b) noexcept { return __a.get() == __b.get(); }
template<class _Tp> bool operator==(const shared_ptr<_Tp> &__a, nullptr_t) noexcept { return !__a; }
#ifdef _CXX_SPACESHIP
template<class _Tp, class _Up> strong_ordering operator<=>(const shared_ptr<_Tp> &__a, const shared_ptr<_Up> &__b) noexcept { return compare_three_way()(__a.get(), __b.get()); }
template<class _Tp> strong_ordering operator<=>(const shared_ptr<_Tp> &__a, nullptr_t) noexcept { return compare_three_way()(__a.get(), static_cast<typename shared_ptr<_Tp>::element_type *>(nullptr)); }
#else
template<class _Tp> bool operator==(nullptr_t, const shared_ptr<_Tp> &__a) noexcept { return !__a; }
template<class _Tp> bool operator!=(const shared_ptr<_Tp> &__a, nullptr_t) noexcept { return bool(__a); }
template<class _Tp> bool operator!=(nullptr_t, const shared_ptr<_Tp> &__a) noexcept { return bool(__a); }
template<class _Tp, class _Up> bool operator!=(const shared_ptr<_Tp> &__a, const shared_ptr<_Up> &__b) noexcept { return __a.get() != __b.get(); }
template<class _Tp, class _Up> bool operator<(const shared_ptr<_Tp> &__a, const shared_ptr<_Up> &__b) noexcept { return less<common_type_t<typename shared_ptr<_Tp>::element_type *, typename shared_ptr<_Up>::element_type *>>()(__a.get(), __b.get()); }
template<class _Tp, class _Up> bool operator>(const shared_ptr<_Tp> &__a, const shared_ptr<_Up> &__b) noexcept { return __b < __a; }
template<class _Tp, class _Up> bool operator<=(const shared_ptr<_Tp> &__a, const shared_ptr<_Up> &__b) noexcept { return !(__b < __a); }
template<class _Tp, class _Up> bool operator>=(const shared_ptr<_Tp> &__a, const shared_ptr<_Up> &__b) noexcept { return !(__a < __b); }
#endif
template<class _Tp> void swap(shared_ptr<_Tp> &__a, shared_ptr<_Tp> &__b) noexcept { __a.swap(__b); }
template<class _Tp> void swap(weak_ptr<_Tp> &__a, weak_ptr<_Tp> &__b) noexcept { __a.swap(__b); }
template<class _Cp, class _Tr, class _Tp> basic_ostream<_Cp, _Tr> &operator<<(basic_ostream<_Cp, _Tr> &__o, const shared_ptr<_Tp> &__s) { __o << __s.get(); return __o; }
template<class _Tp> struct hash<shared_ptr<_Tp>> { size_t operator()(const shared_ptr<_Tp> &__s) const noexcept { return reinterpret_cast<size_t>(__s.get()); } };

/* in the order of the owners, not of the pointers */
template<class _Tp = void> struct owner_less;
template<class _Sp> struct __owner_less { template<class _Ap, class _Bp> bool operator()(const _Ap &__a, const _Bp &__b) const noexcept { return __a.owner_before(__b); } };
template<class _Tp> struct owner_less<shared_ptr<_Tp>> : __owner_less<_Tp> {};
template<class _Tp> struct owner_less<weak_ptr<_Tp>> : __owner_less<_Tp> {};
template<> struct owner_less<void> : __owner_less<void> { using is_transparent = void; };

/* one shared_ptr used by several threads.  They take turns at a lock of the runtime. */
struct __sp_lock { const void *_M_p; explicit __sp_lock(const void *) noexcept; ~__sp_lock(); };
template<class _Tp> bool atomic_is_lock_free(const shared_ptr<_Tp> *) { return false; }
template<class _Tp> shared_ptr<_Tp> atomic_load(const shared_ptr<_Tp> *__p) { __sp_lock __l(__p); return *__p; }
template<class _Tp> shared_ptr<_Tp> atomic_exchange(shared_ptr<_Tp> *__p, shared_ptr<_Tp> __v) { { __sp_lock __l(__p); __p->swap(__v); } return __v; }
template<class _Tp> void atomic_store(shared_ptr<_Tp> *__p, shared_ptr<_Tp> __v) { std::atomic_exchange(__p, static_cast<shared_ptr<_Tp> &&>(__v)); }
template<class _Tp> bool atomic_compare_exchange_strong(shared_ptr<_Tp> *__p, shared_ptr<_Tp> *__old, shared_ptr<_Tp> __v)
{
    shared_ptr<_Tp> __was;                                   /* what goes away does so without the lock */
    __sp_lock __l(__p);
    if (__p->get() == __old->get() && !__p->owner_before(*__old) && !__old->owner_before(*__p)) { __was.swap(*__p); __p->swap(__v); return true; }
    __was = *__p;
    __old->swap(__was);
    return false;
}
template<class _Tp> bool atomic_compare_exchange_weak(shared_ptr<_Tp> *__p, shared_ptr<_Tp> *__old, shared_ptr<_Tp> __v) { return std::atomic_compare_exchange_strong(__p, __old, static_cast<shared_ptr<_Tp> &&>(__v)); }

}

#endif
