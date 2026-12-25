/* cxx/tree.h -- the sorted tree under map, multimap, set and multiset.
 *
 * A red-black tree.  Walking and balancing it does not depend on the types: those functions are in the
 * runtime (cxxrt/tree.cpp).  The end of the tree is a node without a value, inside the container: its left is
 * the root, its right the first node, its up the last one. */
#ifndef _CXX_TREE_H
#define _CXX_TREE_H

#include <cxx/func.h>
#include <cxx/nodeh.h>

namespace std {

struct __tree_base { __tree_base *_M_up, *_M_left, *_M_right; bool _M_red; };
__tree_base *__tree_next(const __tree_base *) noexcept;
__tree_base *__tree_prev(const __tree_base *) noexcept;
/* puts a node under __up, where nothing is yet */
void __tree_link(__tree_base *__node, __tree_base *__up, bool __left, __tree_base *__end) noexcept;
void __tree_unlink(__tree_base *__node, __tree_base *__end) noexcept;
/* all nodes go from one end to another, which has none */
void __tree_steal(__tree_base *__end, __tree_base *__from) noexcept;

template<class _Val> struct __tree_node : __tree_base {
    union { _Val _M_v; };
    __tree_node() {}
    ~__tree_node() {}
};

template<class _Val, bool _Const> class __tree_iter {
    __tree_base *_M_p;
    template<class, class, class, class, bool, bool> friend class __tree;
    template<class, bool> friend class __tree_iter;
public:
    using iterator_category = bidirectional_iterator_tag;
    using value_type = _Val;
    using difference_type = ptrdiff_t;
    using reference = conditional_t<_Const, const _Val &, _Val &>;
    using pointer = conditional_t<_Const, const _Val *, _Val *>;
    __tree_iter() noexcept : _M_p(nullptr) {}
    explicit __tree_iter(const __tree_base *__p) noexcept : _M_p(const_cast<__tree_base *>(__p)) {}
    template<bool _Other, enable_if_t<_Const && !_Other, int> = 0> __tree_iter(const __tree_iter<_Val, _Other> &__i) noexcept : _M_p(__i._M_p) {}
    reference operator*() const noexcept { return static_cast<__tree_node<_Val> *>(_M_p)->_M_v; }
    pointer operator->() const noexcept { return __builtin_addressof(static_cast<__tree_node<_Val> *>(_M_p)->_M_v); }
    __tree_iter &operator++() noexcept { _M_p = std::__tree_next(_M_p); return *this; }
    __tree_iter operator++(int) noexcept { __tree_iter __t = *this; _M_p = std::__tree_next(_M_p); return __t; }
    __tree_iter &operator--() noexcept { _M_p = std::__tree_prev(_M_p); return *this; }
    __tree_iter operator--(int) noexcept { __tree_iter __t = *this; _M_p = std::__tree_prev(_M_p); return __t; }
    friend bool operator==(const __tree_iter &__a, const __tree_iter &__b) noexcept { return __a._M_p == __b._M_p; }
#ifndef _CXX_SPACESHIP
    friend bool operator!=(const __tree_iter &__a, const __tree_iter &__b) noexcept { return __a._M_p != __b._M_p; }
#endif
};

/* all that the four containers have in common.  _Map: the values are pairs, the key is the first; _Multi: equal keys may be there */
template<class _Key, class _Val, class _Cmp, class _Al, bool _Map, bool _Multi> class __tree {
protected:
    using _Node = __tree_node<_Val>;
    using _Nal = __rebind_to<_Al, _Node>;
    using _Nt = allocator_traits<_Nal>;
    struct _Impl : _Nal {
        __tree_base _M_end;
        size_t _M_n;
        _Cmp _M_c;
        _Impl(const _Nal &__a, const _Cmp &__c) : _Nal(__a), _M_n(0), _M_c(__c) { _M_clean(); }
        void _M_clean() noexcept { _M_end._M_left = nullptr; _M_end._M_up = _M_end._M_right = &_M_end; _M_end._M_red = false; _M_n = 0; }
    } _M_i;
    template<class, class, class, class, bool, bool> friend class __tree;

    static const _Key &_S_key(const __tree_base *__p) noexcept { return std::__key_of<_Map>(static_cast<const _Node *>(__p)->_M_v); }
    bool _M_less(const _Key &__a, const __tree_base *__b) const { return _M_i._M_c(__a, _S_key(__b)); }
    bool _M_less(const __tree_base *__a, const _Key &__b) const { return _M_i._M_c(_S_key(__a), __b); }

    template<class... _Args> _Node *_M_make(_Args &&...__args)
    {
        __mem_guard<_Nal> __m(_M_i, 1);
        _Node *__p = ::new (static_cast<void *>(__m.__get())) _Node;
        _Nt::construct(_M_i, __builtin_addressof(__p->_M_v), static_cast<_Args &&>(__args)...);
        return __m.__release();
    }
    void _M_free(__tree_base *__b) noexcept
    {
        _Node *__p = static_cast<_Node *>(__b);
        _Nt::destroy(_M_i, __builtin_addressof(__p->_M_v));
        _Nt::deallocate(_M_i, __p, 1);
    }
    void _M_free_all(__tree_base *__p) noexcept
    {
        while (__p) { __tree_base *__l = __p->_M_left; _M_free_all(__p->_M_right); _M_free(__p); __p = __l; }
    }
    template<bool _Move> __tree_base *_M_copy(const __tree_base *__from, __tree_base *__up)
    {
        const _Node *__f = static_cast<const _Node *>(__from);
        _Node *__p;
        if constexpr (_Move) __p = _M_make(static_cast<_Val &&>(const_cast<_Val &>(__f->_M_v)));
        else __p = _M_make(__f->_M_v);
        __p->_M_red = __f->_M_red;
        __p->_M_up = __up;
        __p->_M_left = __p->_M_right = nullptr;
        _CXX_TRY {
            if (__f->_M_left) __p->_M_left = _M_copy<_Move>(__f->_M_left, __p);
            if (__f->_M_right) __p->_M_right = _M_copy<_Move>(__f->_M_right, __p);
        } _CXX_CATCH_ALL { _M_free_all(__p); _CXX_RETHROW; }
        return __p;
    }
    template<bool _Move> void _M_copy_all(const __tree &__t)  /* this one is empty */
    {
        if (!__t._M_i._M_n) return;
        __tree_base *__e = &_M_i._M_end, *__r = _M_copy<_Move>(__t._M_i._M_end._M_left, __e);
        __e->_M_left = __r;
        while (__r->_M_left) __r = __r->_M_left;
        __e->_M_right = __r;
        for (__r = __e->_M_left; __r->_M_right; ) __r = __r->_M_right;
        __e->_M_up = __r;
        _M_i._M_n = __t._M_i._M_n;
    }
    void _M_steal(__tree &__t) noexcept { std::__tree_steal(&_M_i._M_end, &__t._M_i._M_end); _M_i._M_n = __t._M_i._M_n; __t._M_i._M_n = 0; }

    /* where a key belongs: under __up; or the node that has it already */
    struct _Spot { __tree_base *__up; bool __left; __tree_base *__same; };
    _Spot _M_spot(const _Key &__k) const
    {
        __tree_base *__up = const_cast<__tree_base *>(&_M_i._M_end), *__p = __up->_M_left, *__before = nullptr;
        bool __left = true;
        while (__p) {
            __up = __p;
            __left = _M_less(__k, __p);
            if (__left) __p = __p->_M_left;
            else { __before = __p; __p = __p->_M_right; }
        }
        if constexpr (!_Multi) if (__before && !_M_less(__before, __k)) return {__up, false, __before};
        return {__up, __left, nullptr};
    }
    /* between two neighbours */
    static _Spot _S_between(__tree_base *__a, __tree_base *__b) noexcept
    {
        if (!__b->_M_left) return {__b, true, nullptr};
        return {__a, false, nullptr};
    }
    /* right before __h if that is possible, else as near as can be */
    _Spot _M_spot(const __tree_base *__h, const _Key &__k) const
    {
        const __tree_base *__e = &_M_i._M_end;
        __tree_base *__b = const_cast<__tree_base *>(__h), *__a = __b == __e->_M_right ? nullptr : __b == __e ? __e->_M_up : std::__tree_prev(__b);
        if constexpr (_Multi) {
            if (__b != __e && _M_less(__b, __k)) {           /* it has to come later: as early as possible */
                __tree_base *__up = const_cast<__tree_base *>(__e), *__p = __up->_M_left;
                bool __left = true;
                while (__p) { __up = __p; __left = !_M_less(__p, __k); __p = __left ? __p->_M_left : __p->_M_right; }
                return {__up, __left, nullptr};
            }
            if (__a && _M_less(__k, __a)) return _M_spot(__k);
        } else {
            if (__b != __e && !_M_less(__k, __b)) return _M_spot(__k);
            if (__a && !_M_less(__a, __k)) return _M_spot(__k);
        }
        return _S_between(__a, __b);
    }
    __tree_base *_M_hang(const _Spot &__s, __tree_base *__p) noexcept { std::__tree_link(__p, __s.__up, __s.__left, &_M_i._M_end); ++_M_i._M_n; return __p; }
    /* a finished node goes in, or ends */
    template<class... _Hint> pair<__tree_base *, bool> _M_enter(__tree_base *__p, _Hint... __h)
    {
        _Spot __s;
        _CXX_TRY { __s = _M_spot(__h..., _S_key(__p)); } _CXX_CATCH_ALL { _M_free(__p); _CXX_RETHROW; }
        if (__s.__same) { _M_free(__p); return {__s.__same, false}; }
        return {_M_hang(__s, __p), true};
    }
    template<class _Kt> __tree_base *_M_lower(const _Kt &__k) const
    {
        const __tree_base *__e = &_M_i._M_end;
        for (const __tree_base *__p = __e->_M_left; __p; ) if (_M_i._M_c(_S_key(__p), __k)) __p = __p->_M_right; else { __e = __p; __p = __p->_M_left; }
        return const_cast<__tree_base *>(__e);
    }
    template<class _Kt> __tree_base *_M_upper(const _Kt &__k) const
    {
        const __tree_base *__e = &_M_i._M_end;
        for (const __tree_base *__p = __e->_M_left; __p; ) if (_M_i._M_c(__k, _S_key(__p))) { __e = __p; __p = __p->_M_left; } else __p = __p->_M_right;
        return const_cast<__tree_base *>(__e);
    }
    template<class _Kt> __tree_base *_M_find(const _Kt &__k) const
    {
        __tree_base *__p = _M_lower(__k);
        return __p == &_M_i._M_end || _M_i._M_c(__k, _S_key(__p)) ? const_cast<__tree_base *>(&_M_i._M_end) : __p;
    }
    template<class _Kt> size_t _M_count(const _Kt &__k) const
    {
        size_t __n = 0;
        for (__tree_base *__p = _M_lower(__k), *__e = _M_upper(__k); __p != __e; __p = std::__tree_next(__p)) ++__n;
        return __n;
    }
public:
    using key_type = _Key;
    using value_type = _Val;
    using key_compare = _Cmp;
    using allocator_type = _Al;
    using size_type = size_t;
    using difference_type = ptrdiff_t;
    using reference = _Val &;
    using const_reference = const _Val &;
    using pointer = typename allocator_traits<_Al>::pointer;
    using const_pointer = typename allocator_traits<_Al>::const_pointer;
    using iterator = __tree_iter<_Val, !_Map>;
    using const_iterator = __tree_iter<_Val, true>;
    using reverse_iterator = std::reverse_iterator<iterator>;
    using const_reverse_iterator = std::reverse_iterator<const_iterator>;
    using node_type = __node_handle<_Node, _Key, _Val, _Nal, _Map>;
    using insert_return_type = __node_insert<iterator, node_type>;

protected:
    static const __tree_base *_S_at(const_iterator __i) noexcept { return __i._M_p; }
    using __ins_t = conditional_t<_Multi, iterator, pair<iterator, bool>>;
    static __ins_t _S_result(const pair<__tree_base *, bool> &__r) noexcept
    {
        if constexpr (_Multi) return iterator(__r.first);
        else return __ins_t(iterator(__r.first), __r.second);
    }
    explicit __tree(const _Cmp &__c, const _Al &__a) : _M_i(_Nal(__a), __c) {}
    __tree(const __tree &__t) : __tree(__t, _Al(_Nt::select_on_container_copy_construction(__t._M_i))) {}
    __tree(const __tree &__t, const _Al &__a) : _M_i(_Nal(__a), __t._M_i._M_c) { _M_copy_all<false>(__t); }
    __tree(__tree &&__t) noexcept(is_nothrow_copy_constructible_v<_Cmp>) : _M_i(__t._M_i, __t._M_i._M_c) { _M_steal(__t); }
    __tree(__tree &&__t, const _Al &__a) : _M_i(_Nal(__a), __t._M_i._M_c)
    {
        if (std::__alloc_same<_Nal>(_M_i, __t._M_i)) _M_steal(__t);
        else { _M_copy_all<true>(__t); __t.clear(); }
    }
    ~__tree() { _M_free_all(_M_i._M_end._M_left); }
    __tree &operator=(const __tree &__t)
    {
        if (this == __builtin_addressof(__t)) return *this;
        clear();
        if constexpr (_Nt::propagate_on_container_copy_assignment::value) static_cast<_Nal &>(_M_i) = static_cast<const _Nal &>(__t._M_i);
        _M_i._M_c = __t._M_i._M_c;
        _M_copy_all<false>(__t);
        return *this;
    }
    __tree &operator=(__tree &&__t) noexcept(_Nt::is_always_equal::value && is_nothrow_move_assignable_v<_Cmp>)
    {
        if (this == __builtin_addressof(__t)) return *this;
        clear();
        _M_i._M_c = static_cast<_Cmp &&>(__t._M_i._M_c);
        if (_Nt::propagate_on_container_move_assignment::value || std::__alloc_same<_Nal>(_M_i, __t._M_i)) {
            if constexpr (_Nt::propagate_on_container_move_assignment::value) static_cast<_Nal &>(_M_i) = static_cast<_Nal &&>(__t._M_i);
            _M_steal(__t);
        } else { _M_copy_all<true>(__t); __t.clear(); }
        return *this;
    }
public:
    _Al get_allocator() const noexcept { return _Al(static_cast<const _Nal &>(_M_i)); }
    _Cmp key_comp() const { return _M_i._M_c; }

    iterator begin() noexcept { return iterator(_M_i._M_end._M_right); }
    const_iterator begin() const noexcept { return const_iterator(_M_i._M_end._M_right); }
    iterator end() noexcept { return iterator(&_M_i._M_end); }
    const_iterator end() const noexcept { return const_iterator(&_M_i._M_end); }
    const_iterator cbegin() const noexcept { return begin(); }
    const_iterator cend() const noexcept { return end(); }
    reverse_iterator rbegin() noexcept { return reverse_iterator(end()); }
    const_reverse_iterator rbegin() const noexcept { return const_reverse_iterator(end()); }
    reverse_iterator rend() noexcept { return reverse_iterator(begin()); }
    const_reverse_iterator rend() const noexcept { return const_reverse_iterator(begin()); }
    const_reverse_iterator crbegin() const noexcept { return const_reverse_iterator(end()); }
    const_reverse_iterator crend() const noexcept { return const_reverse_iterator(begin()); }
    [[nodiscard]] bool empty() const noexcept { return _M_i._M_n == 0; }
    size_t size() const noexcept { return _M_i._M_n; }
    size_t max_size() const noexcept { return _Nt::max_size(_M_i); }

    template<class... _Args> __ins_t emplace(_Args &&...__args) { return _S_result(_M_enter(_M_make(static_cast<_Args &&>(__args)...))); }
    template<class... _Args> iterator emplace_hint(const_iterator __h, _Args &&...__args) { return iterator(_M_enter(_M_make(static_cast<_Args &&>(__args)...), static_cast<const __tree_base *>(__h._M_p)).first); }
    __ins_t insert(const _Val &__v)
    {
        const _Spot __s = _M_spot(std::__key_of<_Map>(__v));
        if (__s.__same) return _S_result({__s.__same, false});
        return _S_result({_M_hang(__s, _M_make(__v)), true});
    }
    __ins_t insert(_Val &&__v)
    {
        const _Spot __s = _M_spot(std::__key_of<_Map>(__v));
        if (__s.__same) return _S_result({__s.__same, false});
        return _S_result({_M_hang(__s, _M_make(static_cast<_Val &&>(__v))), true});
    }
    template<class _Pr, enable_if_t<_Map && is_constructible_v<_Val, _Pr>, int> = 0> __ins_t insert(_Pr &&__v) { return emplace(static_cast<_Pr &&>(__v)); }
    iterator insert(const_iterator __h, const _Val &__v)
    {
        const _Spot __s = _M_spot(__h._M_p, std::__key_of<_Map>(__v));
        return iterator(__s.__same ? __s.__same : _M_hang(__s, _M_make(__v)));
    }
    iterator insert(const_iterator __h, _Val &&__v)
    {
        const _Spot __s = _M_spot(__h._M_p, std::__key_of<_Map>(__v));
        return iterator(__s.__same ? __s.__same : _M_hang(__s, _M_make(static_cast<_Val &&>(__v))));
    }
    template<class _Pr, enable_if_t<_Map && is_constructible_v<_Val, _Pr>, int> = 0> iterator insert(const_iterator __h, _Pr &&__v) { return emplace_hint(__h, static_cast<_Pr &&>(__v)); }
    template<class _It, __need_input<_It> = 0> void insert(_It __first, _It __last) { for (; __first != __last; ++__first) emplace_hint(end(), *__first); }
    void insert(initializer_list<_Val> __l) { for (const _Val &__v : __l) insert(end(), __v); }

    iterator erase(const_iterator __i) noexcept
    {
        __tree_base *__n = std::__tree_next(__i._M_p);
        std::__tree_unlink(__i._M_p, &_M_i._M_end);
        --_M_i._M_n;
        _M_free(__i._M_p);
        return iterator(__n);
    }
    template<class _It, enable_if_t<_Map && is_same_v<_It, iterator>, int> = 0> iterator erase(_It __i) noexcept { return erase(const_iterator(__i)); }
    iterator erase(const_iterator __first, const_iterator __last) noexcept
    {
        if (__first == begin() && __last == end()) clear();
        else while (__first != __last) __first = erase(__first);
        return iterator(__last._M_p);
    }
    size_t erase(const _Key &__k)
    {
        const size_t __n = _M_i._M_n;
        erase(const_iterator(_M_lower(__k)), const_iterator(_M_upper(__k)));
        return __n - _M_i._M_n;
    }
    void clear() noexcept { _M_free_all(_M_i._M_end._M_left); _M_i._M_clean(); }
    void swap(__tree &__t) noexcept(_Nt::is_always_equal::value && is_nothrow_swappable_v<_Cmp>)
    {
        __tree_base __e;
        std::__tree_steal(&__e, &_M_i._M_end);
        std::__tree_steal(&_M_i._M_end, &__t._M_i._M_end);
        std::__tree_steal(&__t._M_i._M_end, &__e);
        std::swap(_M_i._M_n, __t._M_i._M_n);
        std::__swap_adl(_M_i._M_c, __t._M_i._M_c);
        std::__alloc_swap(static_cast<_Nal &>(_M_i), static_cast<_Nal &>(__t._M_i));
    }

    node_type extract(const_iterator __i) noexcept { std::__tree_unlink(__i._M_p, &_M_i._M_end); --_M_i._M_n; return node_type(static_cast<_Node *>(__i._M_p), _M_i); }
    node_type extract(const _Key &__k) { const_iterator __i(_M_find(__k)); return __i == end() ? node_type() : extract(__i); }
    conditional_t<_Multi, iterator, insert_return_type> insert(node_type &&__h)
    {
        if (!__h._M_p) {
            if constexpr (_Multi) return end();
            else return {end(), false, node_type()};
        }
        const _Spot __s = _M_spot(_S_key(__h._M_p));
        if constexpr (_Multi) return iterator(_M_hang(__s, __h._M_give()));
        else {
            if (__s.__same) return {iterator(__s.__same), false, static_cast<node_type &&>(__h)};
            return {iterator(_M_hang(__s, __h._M_give())), true, node_type()};
        }
    }
    iterator insert(const_iterator __at, node_type &&__h)
    {
        if (!__h._M_p) return end();
        const _Spot __s = _M_spot(__at._M_p, _S_key(__h._M_p));
        return iterator(__s.__same ? __s.__same : _M_hang(__s, __h._M_give()));
    }
    template<class _Cmp2, bool _Multi2> void merge(__tree<_Key, _Val, _Cmp2, _Al, _Map, _Multi2> &__t)
    {
        if (static_cast<void *>(&__t) == static_cast<void *>(this)) return;
        for (__tree_base *__p = __t._M_i._M_end._M_right; __p != &__t._M_i._M_end; ) {
            __tree_base *__n = std::__tree_next(__p);
            const _Spot __s = _M_spot(_S_key(__p));
            if (!__s.__same) { std::__tree_unlink(__p, &__t._M_i._M_end); --__t._M_i._M_n; _M_hang(__s, __p); }
            __p = __n;
        }
    }
    template<class _Cmp2, bool _Multi2> void merge(__tree<_Key, _Val, _Cmp2, _Al, _Map, _Multi2> &&__t) { merge(__t); }

    iterator find(const _Key &__k) { return iterator(_M_find(__k)); }
    const_iterator find(const _Key &__k) const { return const_iterator(_M_find(__k)); }
    size_t count(const _Key &__k) const { if constexpr (_Multi) return _M_count(__k); else return _M_find(__k) != &_M_i._M_end; }
    iterator lower_bound(const _Key &__k) { return iterator(_M_lower(__k)); }
    const_iterator lower_bound(const _Key &__k) const { return const_iterator(_M_lower(__k)); }
    iterator upper_bound(const _Key &__k) { return iterator(_M_upper(__k)); }
    const_iterator upper_bound(const _Key &__k) const { return const_iterator(_M_upper(__k)); }
    pair<iterator, iterator> equal_range(const _Key &__k) { return {iterator(_M_lower(__k)), iterator(_M_upper(__k))}; }
    pair<const_iterator, const_iterator> equal_range(const _Key &__k) const { return {const_iterator(_M_lower(__k)), const_iterator(_M_upper(__k))}; }
#ifdef _CXX20
    bool contains(const _Key &__k) const { return _M_find(__k) != &_M_i._M_end; }
    template<class _Kt, class _Cc = _Cmp, __need_transparent<_Cc> = 0> bool contains(const _Kt &__k) const { return _M_find(__k) != &_M_i._M_end; }
#endif
    /* with a comparison that takes other types, also other keys */
    template<class _Kt, class _Cc = _Cmp, __need_transparent<_Cc> = 0> iterator find(const _Kt &__k) { return iterator(_M_find(__k)); }
    template<class _Kt, class _Cc = _Cmp, __need_transparent<_Cc> = 0> const_iterator find(const _Kt &__k) const { return const_iterator(_M_find(__k)); }
    template<class _Kt, class _Cc = _Cmp, __need_transparent<_Cc> = 0> size_t count(const _Kt &__k) const { return _M_count(__k); }
    template<class _Kt, class _Cc = _Cmp, __need_transparent<_Cc> = 0> iterator lower_bound(const _Kt &__k) { return iterator(_M_lower(__k)); }
    template<class _Kt, class _Cc = _Cmp, __need_transparent<_Cc> = 0> const_iterator lower_bound(const _Kt &__k) const { return const_iterator(_M_lower(__k)); }
    template<class _Kt, class _Cc = _Cmp, __need_transparent<_Cc> = 0> iterator upper_bound(const _Kt &__k) { return iterator(_M_upper(__k)); }
    template<class _Kt, class _Cc = _Cmp, __need_transparent<_Cc> = 0> const_iterator upper_bound(const _Kt &__k) const { return const_iterator(_M_upper(__k)); }
    template<class _Kt, class _Cc = _Cmp, __need_transparent<_Cc> = 0> pair<iterator, iterator> equal_range(const _Kt &__k) { return {iterator(_M_lower(__k)), iterator(_M_upper(__k))}; }
    template<class _Kt, class _Cc = _Cmp, __need_transparent<_Cc> = 0> pair<const_iterator, const_iterator> equal_range(const _Kt &__k) const { return {const_iterator(_M_lower(__k)), const_iterator(_M_upper(__k))}; }

    template<class _Pr> size_t __erase_if(_Pr &__p)
    {
        const size_t __n = _M_i._M_n;
        for (iterator __i = begin(); __i != end(); ) if (__p(*__i)) __i = erase(const_iterator(__i)); else ++__i;
        return __n - _M_i._M_n;
    }
};

#define _CXX_TREE_OP(__type) template<class _Key, class _Val, class _Cmp, class _Al, bool _Map, bool _Multi> __type operator
#define _CXX_TREE_ARGS (const __tree<_Key, _Val, _Cmp, _Al, _Map, _Multi> &__a, const __tree<_Key, _Val, _Cmp, _Al, _Map, _Multi> &__b)
_CXX_TREE_OP(bool)==_CXX_TREE_ARGS { return __a.size() == __b.size() && std::equal(__a.begin(), __a.end(), __b.begin()); }
#ifdef _CXX_SPACESHIP
_CXX_TREE_OP(__synth3_t<_Val>)<=>_CXX_TREE_ARGS { return std::lexicographical_compare_three_way(__a.begin(), __a.end(), __b.begin(), __b.end(), std::__synth3way); }
#else
_CXX_TREE_OP(bool)!=_CXX_TREE_ARGS { return !(__a == __b); }
_CXX_TREE_OP(bool)<_CXX_TREE_ARGS { return std::lexicographical_compare(__a.begin(), __a.end(), __b.begin(), __b.end()); }
_CXX_TREE_OP(bool)>_CXX_TREE_ARGS { return __b < __a; }
_CXX_TREE_OP(bool)<=_CXX_TREE_ARGS { return !(__b < __a); }
_CXX_TREE_OP(bool)>=_CXX_TREE_ARGS { return !(__a < __b); }
#endif
#undef _CXX_TREE_OP
#undef _CXX_TREE_ARGS

template<class _Cmp, class _Al> using __need_cmp_al = enable_if_t<!__is_alloc_v<_Cmp> && __is_alloc_v<_Al>, int>;

/* the constructors, which are not inherited */
#define _CXX_TREE_MEMBERS(__name, __base) \
    __name() : __base(_Cmp(), _Al()) {} \
    explicit __name(const _Cmp &__c, const _Al &__a = _Al()) : __base(__c, __a) {} \
    explicit __name(const _Al &__a) : __base(_Cmp(), __a) {} \
    template<class _It, __need_input<_It> = 0> __name(_It __first, _It __last, const _Cmp &__c = _Cmp(), const _Al &__a = _Al()) : __base(__c, __a) { this->insert(__first, __last); } \
    template<class _It, __need_input<_It> = 0> __name(_It __first, _It __last, const _Al &__a) : __base(_Cmp(), __a) { this->insert(__first, __last); } \
    __name(initializer_list<value_type> __l, const _Cmp &__c = _Cmp(), const _Al &__a = _Al()) : __base(__c, __a) { this->insert(__l); } \
    __name(initializer_list<value_type> __l, const _Al &__a) : __base(_Cmp(), __a) { this->insert(__l); } \
    __name(const __name &) = default; \
    __name(__name &&) = default; \
    __name(const __name &__t, const __same_type_t<_Al> &__a) : __base(__t, __a) {} \
    __name(__name &&__t, const __same_type_t<_Al> &__a) : __base(static_cast<__base &&>(__t), __a) {} \
    ~__name() = default; \
    __name &operator=(const __name &) = default; \
    __name &operator=(__name &&) = default; \
    __name &operator=(initializer_list<value_type> __l) { this->clear(); this->insert(__l); return *this; }

}

#endif
