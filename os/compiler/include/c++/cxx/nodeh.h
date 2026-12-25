/* cxx/nodeh.h -- one element taken out of a map or set, to be put into another (extract, node_type) */
#ifndef _CXX_NODEH_H
#define _CXX_NODEH_H

#include <cxx/alloc.h>
#include <cxx/pair.h>

namespace std {

/* the key of a map's or a set's value */
template<bool _Map, class _Val> constexpr const auto &__key_of(const _Val &__v) noexcept
{
    if constexpr (_Map) return __v.first;
    else return __v;
}

template<class _Node, class _Key, class _Val, class _Al, bool _Map> class __node_handle {
    using _Nt = allocator_traits<_Al>;                       /* _Al makes nodes */
    _Node *_M_p;
    union { _Al _M_a; };                                     /* there while _M_p is */
    template<class, class, class, class, bool, bool> friend class __tree;
    template<class, class, class, class, class, bool, bool> friend class __hash_table;
    __node_handle(_Node *__p, const _Al &__a) noexcept : _M_p(__p) { if (__p) ::new (static_cast<void *>(__builtin_addressof(_M_a))) _Al(__a); }
    _Node *_M_give() noexcept { _Node *__p = _M_p; if (__p) { _M_p = nullptr; _M_a.~_Al(); } return __p; }
    void _M_end() noexcept
    {
        if (!_M_p) return;
        _Nt::destroy(_M_a, __builtin_addressof(_M_p->_M_v));
        _Nt::deallocate(_M_a, _M_p, 1);
        _M_give();
    }
public:
    using allocator_type = __rebind_to<_Al, _Val>;
    constexpr __node_handle() noexcept : _M_p(nullptr) {}
    __node_handle(__node_handle &&__h) noexcept : _M_p(nullptr) { *this = static_cast<__node_handle &&>(__h); }
    __node_handle &operator=(__node_handle &&__h) noexcept
    {
        if (this == &__h) return *this;
        _M_end();
        if (__h._M_p) {
            ::new (static_cast<void *>(__builtin_addressof(_M_a))) _Al(__h._M_a);
            _M_p = __h._M_give();
        }
        return *this;
    }
    ~__node_handle() { _M_end(); }
    [[nodiscard]] bool empty() const noexcept { return !_M_p; }
    explicit operator bool() const noexcept { return _M_p != nullptr; }
    allocator_type get_allocator() const { return allocator_type(_M_a); }
    template<bool _Is = _Map, enable_if_t<!_Is, int> = 0> _Val &value() const noexcept { return _M_p->_M_v; }
    template<bool _Is = _Map, enable_if_t<_Is, int> = 0> _Key &key() const noexcept { return const_cast<_Key &>(_M_p->_M_v.first); }
    template<bool _Is = _Map, enable_if_t<_Is, int> = 0> auto &mapped() const noexcept { return _M_p->_M_v.second; }
    void swap(__node_handle &__h) noexcept { __node_handle __t(static_cast<__node_handle &&>(__h)); __h = static_cast<__node_handle &&>(*this); *this = static_cast<__node_handle &&>(__t); }
    friend void swap(__node_handle &__a, __node_handle &__b) noexcept { __a.swap(__b); }
};
template<class _It, class _Nh> struct __node_insert { _It position; bool inserted; _Nh node; };

}

#endif
