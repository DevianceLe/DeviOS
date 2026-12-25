/* cxx/hashtable.h -- the hash table under unordered_map, unordered_multimap, unordered_set and unordered_multiset.
 *
 * All elements hang in one chain; those of a bucket stand together, equal ones too.  A bucket is a pointer to the
 * link BEFORE its first element.  Every node keeps its hash, so all work on chain and buckets is independent of the
 * types and stands in the runtime (cxxrt/hashtable.cpp). */
#ifndef _CXX_HASHTABLE_H
#define _CXX_HASHTABLE_H

#include <cxx/func.h>
#include <cxx/hash.h>
#include <cxx/nodeh.h>

namespace std {

struct __hash_link { __hash_link *_M_next; };
struct __hash_base : __hash_link { size_t _M_hash; };
struct __hash_core {
    __hash_link **_M_buckets;
    size_t _M_count;                                         /* how many buckets */
    __hash_link _M_first;                                    /* its next is the first element */
    size_t _M_n;                                             /* how many elements */
    size_t _M_most;                                          /* with more than these there have to be more buckets */
    float _M_load;                                           /* the most elements per bucket */
    __hash_link *_M_one;                                     /* the only bucket while there is no other */

    void __init() noexcept { _M_buckets = &_M_one; _M_count = 1; _M_first._M_next = nullptr; _M_n = _M_most = 0; _M_one = nullptr; }
    size_t __bucket(const __hash_link *__p) const noexcept { return static_cast<const __hash_base *>(__p)->_M_hash % _M_count; }
    __hash_link *__before(const __hash_link *) const noexcept;
    void __put(__hash_base *) noexcept;                      /* at the beginning of its bucket */
    void __put_after(__hash_link *, __hash_base *) noexcept; /* beside an equal one */
    void __take_out(__hash_link *__before) noexcept;         /* the one after this link */
    size_t __room_for(size_t __more) noexcept;               /* so many buckets are needed first; 0: there is room */
    size_t __fit(size_t __buckets) noexcept;                 /* the next good number of buckets */
    size_t __least(size_t __elements) const noexcept;        /* so many buckets for so many elements */
    void __spread(__hash_link **, size_t, bool __multi) noexcept;     /* over other buckets */
    void __adopt(__hash_core &) noexcept;                    /* takes over everything of another table */
    void __forget() noexcept;                                /* no elements any more */
};

template<class _Val> struct __hash_node : __hash_base {
    union { _Val _M_v; };
    __hash_node() {}
    ~__hash_node() {}
};

template<class _Val, bool _Const> class __hash_iter {
    __hash_link *_M_p;
    template<class, class, class, class, class, bool, bool> friend class __hash_table;
    template<class, bool> friend class __hash_iter;
public:
    using iterator_category = forward_iterator_tag;
    using value_type = _Val;
    using difference_type = ptrdiff_t;
    using reference = conditional_t<_Const, const _Val &, _Val &>;
    using pointer = conditional_t<_Const, const _Val *, _Val *>;
    __hash_iter() noexcept : _M_p(nullptr) {}
    explicit __hash_iter(__hash_link *__p) noexcept : _M_p(__p) {}
    template<bool _Other, enable_if_t<_Const && !_Other, int> = 0> __hash_iter(const __hash_iter<_Val, _Other> &__i) noexcept : _M_p(__i._M_p) {}
    reference operator*() const noexcept { return static_cast<__hash_node<_Val> *>(_M_p)->_M_v; }
    pointer operator->() const noexcept { return __builtin_addressof(static_cast<__hash_node<_Val> *>(_M_p)->_M_v); }
    __hash_iter &operator++() noexcept { _M_p = _M_p->_M_next; return *this; }
    __hash_iter operator++(int) noexcept { __hash_iter __t = *this; _M_p = _M_p->_M_next; return __t; }
    friend bool operator==(const __hash_iter &__a, const __hash_iter &__b) noexcept { return __a._M_p == __b._M_p; }
#ifndef _CXX_SPACESHIP
    friend bool operator!=(const __hash_iter &__a, const __hash_iter &__b) noexcept { return __a._M_p != __b._M_p; }
#endif
};
/* walks one bucket */
template<class _Val, bool _Const> class __hash_local {
    __hash_link *_M_p;
    size_t _M_b, _M_count;
    template<class, class, class, class, class, bool, bool> friend class __hash_table;
    template<class, bool> friend class __hash_local;
    void _M_check() noexcept { if (_M_p && static_cast<__hash_base *>(_M_p)->_M_hash % _M_count != _M_b) _M_p = nullptr; }
    __hash_local(__hash_link *__p, size_t __b, size_t __count) noexcept : _M_p(__p), _M_b(__b), _M_count(__count) {}
public:
    using iterator_category = forward_iterator_tag;
    using value_type = _Val;
    using difference_type = ptrdiff_t;
    using reference = conditional_t<_Const, const _Val &, _Val &>;
    using pointer = conditional_t<_Const, const _Val *, _Val *>;
    __hash_local() noexcept : _M_p(nullptr), _M_b(0), _M_count(1) {}
    template<bool _Other, enable_if_t<_Const && !_Other, int> = 0> __hash_local(const __hash_local<_Val, _Other> &__i) noexcept : _M_p(__i._M_p), _M_b(__i._M_b), _M_count(__i._M_count) {}
    reference operator*() const noexcept { return static_cast<__hash_node<_Val> *>(_M_p)->_M_v; }
    pointer operator->() const noexcept { return __builtin_addressof(static_cast<__hash_node<_Val> *>(_M_p)->_M_v); }
    __hash_local &operator++() noexcept { _M_p = _M_p->_M_next; _M_check(); return *this; }
    __hash_local operator++(int) noexcept { __hash_local __t = *this; ++*this; return __t; }
    friend bool operator==(const __hash_local &__a, const __hash_local &__b) noexcept { return __a._M_p == __b._M_p; }
#ifndef _CXX_SPACESHIP
    friend bool operator!=(const __hash_local &__a, const __hash_local &__b) noexcept { return __a._M_p != __b._M_p; }
#endif
};

template<class _Hash, class _Eq> using __need_transparent2 = enable_if_t<__transparent<_Hash> && __transparent<_Eq>, int>;

/* all that the four containers have in common.  _Map: the values are pairs, the key is the first; _Multi: equal keys may be there */
template<class _Key, class _Val, class _Hash, class _Eq, class _Al, bool _Map, bool _Multi> class __hash_table {
protected:
    using _Node = __hash_node<_Val>;
    using _Nal = __rebind_to<_Al, _Node>;
    using _Nt = allocator_traits<_Nal>;
    using _Bal = __rebind_to<_Al, __hash_link *>;
    struct _Impl : _Nal, __hash_core {
        _Hash _M_h;
        _Eq _M_e;
        _Impl(const _Nal &__a, const _Hash &__h, const _Eq &__e) : _Nal(__a), _M_h(__h), _M_e(__e) { this->__init(); this->_M_load = 1; }
    } _M_i;
    template<class, class, class, class, class, bool, bool> friend class __hash_table;

    static const _Key &_S_key(const __hash_link *__p) noexcept { return std::__key_of<_Map>(static_cast<const _Node *>(__p)->_M_v); }
    template<class... _Args> _Node *_M_make(_Args &&...__args)
    {
        __mem_guard<_Nal> __m(_M_i, 1);
        _Node *__p = ::new (static_cast<void *>(__m.__get())) _Node;
        _Nt::construct(_M_i, __builtin_addressof(__p->_M_v), static_cast<_Args &&>(__args)...);
        return __m.__release();
    }
    void _M_free(__hash_link *__b) noexcept
    {
        _Node *__p = static_cast<_Node *>(__b);
        _Nt::destroy(_M_i, __builtin_addressof(__p->_M_v));
        _Nt::deallocate(_M_i, __p, 1);
    }
    void _M_free_all() noexcept { for (__hash_link *__p = _M_i._M_first._M_next; __p; ) { __hash_link *__n = __p->_M_next; _M_free(__p); __p = __n; } }
    void _M_free_buckets() noexcept
    {
        if (_M_i._M_buckets == &_M_i._M_one) return;
        _Bal __a(static_cast<const _Nal &>(_M_i));
        allocator_traits<_Bal>::deallocate(__a, _M_i._M_buckets, _M_i._M_count);
    }
    void _M_rehash(size_t __n)
    {
        if (__n == _M_i._M_count) return;
        _Bal __a(static_cast<const _Nal &>(_M_i));
        __hash_link **__b = allocator_traits<_Bal>::allocate(__a, __n);
        __hash_link **__old = _M_i._M_buckets;
        const size_t __count = _M_i._M_count;
        _M_i.__spread(__b, __n, _Multi);
        if (__old != &_M_i._M_one) allocator_traits<_Bal>::deallocate(__a, __old, __count);
    }
    void _M_room(size_t __more) { const size_t __most = _M_i._M_most, __n = _M_i.__room_for(__more); if (__n) { _CXX_TRY { _M_rehash(__n); } _CXX_CATCH_ALL { _M_i._M_most = __most; _CXX_RETHROW; } } }
    void _M_start(size_t __n) { if (__n) _M_rehash(_M_i.__fit(__n)); }

    /* the link before the first element with this key, or null */
    template<class _Kt> __hash_link *_M_before(const _Kt &__k, size_t __h) const
    {
        const size_t __b = __h % _M_i._M_count;
        __hash_link *__p = _M_i._M_buckets[__b];
        if (!__p) return nullptr;
        for (; __p->_M_next; __p = __p->_M_next) {
            const size_t __x = static_cast<__hash_base *>(__p->_M_next)->_M_hash;
            if (__x == __h) { if (_M_i._M_e(__k, _S_key(__p->_M_next))) return __p; }
            else if (__x % _M_i._M_count != __b) break;
        }
        return nullptr;
    }
    template<class _Kt> __hash_link *_M_find(const _Kt &__k) const
    {
        if (!_M_i._M_n) return nullptr;
        __hash_link *__p = _M_before(__k, _M_i._M_h(__k));
        return __p ? __p->_M_next : nullptr;
    }
    /* behind the last element with the key of this one */
    __hash_link *_M_behind(__hash_link *__p) const
    {
        if (!__p) return nullptr;
        __hash_link *__e = __p->_M_next;
        if constexpr (_Multi) {
            const size_t __h = static_cast<__hash_base *>(__p)->_M_hash;
            while (__e && static_cast<__hash_base *>(__e)->_M_hash == __h && _M_i._M_e(_S_key(__p), _S_key(__e))) __e = __e->_M_next;
        }
        return __e;
    }
    template<class _Kt> size_t _M_count_of(const _Kt &__k) const
    {
        __hash_link *__p = _M_find(__k), *__e = _M_behind(__p);
        size_t __n = 0;
        for (; __p != __e; __p = __p->_M_next) ++__n;
        return __n;
    }
    __hash_link *_M_hang(__hash_base *__p, size_t __h)       /* not there yet */
    {
        _CXX_TRY { _M_room(1); } _CXX_CATCH_ALL { _M_free(__p); _CXX_RETHROW; }
        __p->_M_hash = __h;
        _M_i.__put(__p);
        return __p;
    }
    __hash_link *_M_hang_multi(__hash_base *__p, size_t __h, __hash_link *__hint)
    {
        _M_room(1);
        __p->_M_hash = __h;
        if (!__hint || static_cast<__hash_base *>(__hint)->_M_hash != __h || !_M_i._M_e(_S_key(__p), _S_key(__hint))) __hint = _M_before(_S_key(__p), __h);
        if (__hint) _M_i.__put_after(__hint, __p);
        else _M_i.__put(__p);
        return __p;
    }
    /* a finished node goes in, or ends */
    pair<__hash_link *, bool> _M_enter(__hash_base *__p, __hash_link *__hint = nullptr)
    {
        size_t __h;
        __hash_link *__same = nullptr;
        _CXX_TRY {
            __h = _M_i._M_h(_S_key(__p));
            if constexpr (_Multi) {
                if (__slow_hash<_Hash> && _M_i._M_n <= 20 && !__hint) for (__hint = _M_i._M_first._M_next; __hint && !_M_i._M_e(_S_key(__p), _S_key(__hint)); ) __hint = __hint->_M_next;
                return {_M_hang_multi(__p, __h, __hint), true};
            }
            else __same = _M_before(_S_key(__p), __h);
        } _CXX_CATCH_ALL { _M_free(__p); _CXX_RETHROW; }
        if (__same) { _M_free(__p); return {__same->_M_next, false}; }
        return {_M_hang(__p, __h), true};
    }
    template<class _Vr> pair<__hash_link *, bool> _M_insert(_Vr &&__v)
    {
        if constexpr (_Multi) return _M_enter(_M_make(static_cast<_Vr &&>(__v)));
        else {
            const size_t __h = _M_i._M_h(std::__key_of<_Map>(__v));
            if (__hash_link *__p = _M_before(std::__key_of<_Map>(__v), __h)) return {__p->_M_next, false};
            return {_M_hang(_M_make(static_cast<_Vr &&>(__v)), __h), true};
        }
    }
    template<bool _Move> void _M_copy_all(const __hash_table &__t)    /* this one has no elements */
    {
        _M_i._M_load = __t._M_i._M_load;
        if (__t._M_i._M_count > 1) _M_rehash(__t._M_i._M_count);
        _M_i._M_most = __t._M_i._M_most;
        __hash_link *__last = &_M_i._M_first;
        for (__hash_link *__p = __t._M_i._M_first._M_next; __p; __p = __p->_M_next) {
            _Node *__n;
            if constexpr (_Move) __n = _M_make(static_cast<_Val &&>(static_cast<_Node *>(__p)->_M_v));
            else __n = _M_make(static_cast<const _Node *>(__p)->_M_v);
            __n->_M_hash = static_cast<__hash_base *>(__p)->_M_hash;
            __hash_link *&__b = _M_i._M_buckets[_M_i.__bucket(__n)];
            if (!__b) __b = __last;
            __n->_M_next = nullptr;
            __last->_M_next = __n;
            __last = __n;
            ++_M_i._M_n;
        }
    }
public:
    using key_type = _Key;
    using value_type = _Val;
    using hasher = _Hash;
    using key_equal = _Eq;
    using allocator_type = _Al;
    using size_type = size_t;
    using difference_type = ptrdiff_t;
    using reference = _Val &;
    using const_reference = const _Val &;
    using pointer = typename allocator_traits<_Al>::pointer;
    using const_pointer = typename allocator_traits<_Al>::const_pointer;
    using iterator = __hash_iter<_Val, !_Map>;
    using const_iterator = __hash_iter<_Val, true>;
    using local_iterator = __hash_local<_Val, !_Map>;
    using const_local_iterator = __hash_local<_Val, true>;
    using node_type = __node_handle<_Node, _Key, _Val, _Nal, _Map>;
    using insert_return_type = __node_insert<iterator, node_type>;

protected:
    using __ins_t = conditional_t<_Multi, iterator, pair<iterator, bool>>;
    static __ins_t _S_result(const pair<__hash_link *, bool> &__r) noexcept
    {
        if constexpr (_Multi) return iterator(__r.first);
        else return __ins_t(iterator(__r.first), __r.second);
    }
    __hash_table(size_t __n, const _Hash &__h, const _Eq &__e, const _Al &__a) : _M_i(_Nal(__a), __h, __e) { _M_start(__n); }
    __hash_table(const __hash_table &__t) : __hash_table(__t, _Al(_Nt::select_on_container_copy_construction(__t._M_i))) {}
    __hash_table(const __hash_table &__t, const _Al &__a) : __hash_table(0, __t._M_i._M_h, __t._M_i._M_e, __a) { _M_copy_all<false>(__t); }
    __hash_table(__hash_table &&__t) noexcept(is_nothrow_copy_constructible_v<_Hash> && is_nothrow_copy_constructible_v<_Eq>) : _M_i(__t._M_i, __t._M_i._M_h, __t._M_i._M_e) { _M_i.__adopt(__t._M_i); }
    __hash_table(__hash_table &&__t, const _Al &__a) : __hash_table(0, __t._M_i._M_h, __t._M_i._M_e, __a)
    {
        if (std::__alloc_same<_Nal>(_M_i, __t._M_i)) _M_i.__adopt(__t._M_i);
        else { _M_copy_all<true>(__t); __t.clear(); }
    }
    ~__hash_table() { _M_free_all(); _M_free_buckets(); }
    void _M_empty() noexcept { _M_free_all(); _M_free_buckets(); _M_i.__init(); }
    __hash_table &operator=(const __hash_table &__t)
    {
        if (this == __builtin_addressof(__t)) return *this;
        _M_empty();
        if constexpr (_Nt::propagate_on_container_copy_assignment::value) static_cast<_Nal &>(_M_i) = static_cast<const _Nal &>(__t._M_i);
        _M_i._M_h = __t._M_i._M_h;
        _M_i._M_e = __t._M_i._M_e;
        _M_copy_all<false>(__t);
        return *this;
    }
    __hash_table &operator=(__hash_table &&__t) noexcept(_Nt::is_always_equal::value && is_nothrow_move_assignable_v<_Hash> && is_nothrow_move_assignable_v<_Eq>)
    {
        if (this == __builtin_addressof(__t)) return *this;
        _M_empty();
        _M_i._M_h = static_cast<_Hash &&>(__t._M_i._M_h);
        _M_i._M_e = static_cast<_Eq &&>(__t._M_i._M_e);
        if (_Nt::propagate_on_container_move_assignment::value || std::__alloc_same<_Nal>(_M_i, __t._M_i)) {
            if constexpr (_Nt::propagate_on_container_move_assignment::value) static_cast<_Nal &>(_M_i) = static_cast<_Nal &&>(__t._M_i);
            _M_i.__adopt(__t._M_i);
        } else { _M_copy_all<true>(__t); __t.clear(); }
        return *this;
    }
    template<class _It> static size_t _S_expect(_It __first, _It __last)
    {
        if constexpr (__iter_is<_It, forward_iterator_tag>) return std::distance(__first, __last);
        else return __first != __last;
    }
    /* for the constructors.  Equal keys may be there: buckets for all of them at once; else nobody knows how many will stay */
    template<class _It> void _M_fill(_It __first, _It __last, size_t __n)
    {
        if constexpr (_Multi) {
            const size_t __m = _M_i.__least(_S_expect(__first, __last));
            if (__n < __m) __n = __m;
        }
        _M_start(__n);
        for (; __first != __last; ++__first) emplace(*__first);
    }
public:
    _Al get_allocator() const noexcept { return _Al(static_cast<const _Nal &>(_M_i)); }
    _Hash hash_function() const { return _M_i._M_h; }
    _Eq key_eq() const { return _M_i._M_e; }

    iterator begin() noexcept { return iterator(_M_i._M_first._M_next); }
    const_iterator begin() const noexcept { return const_iterator(_M_i._M_first._M_next); }
    iterator end() noexcept { return iterator(); }
    const_iterator end() const noexcept { return const_iterator(); }
    const_iterator cbegin() const noexcept { return begin(); }
    const_iterator cend() const noexcept { return end(); }
    [[nodiscard]] bool empty() const noexcept { return _M_i._M_n == 0; }
    size_t size() const noexcept { return _M_i._M_n; }
    size_t max_size() const noexcept { return _Nt::max_size(_M_i); }

    template<class... _Args> __ins_t emplace(_Args &&...__args) { return _S_result(_M_enter(_M_make(static_cast<_Args &&>(__args)...))); }
    template<class... _Args> iterator emplace_hint(const_iterator __h, _Args &&...__args) { return iterator(_M_enter(_M_make(static_cast<_Args &&>(__args)...), __h._M_p).first); }
    __ins_t insert(const _Val &__v) { return _S_result(_M_insert(__v)); }
    __ins_t insert(_Val &&__v) { return _S_result(_M_insert(static_cast<_Val &&>(__v))); }
    template<class _Pr, enable_if_t<_Map && is_constructible_v<_Val, _Pr>, int> = 0> __ins_t insert(_Pr &&__v) { return emplace(static_cast<_Pr &&>(__v)); }
    iterator insert(const_iterator __h, const _Val &__v) { if constexpr (_Multi) return emplace_hint(__h, __v); else return iterator(_M_insert(__v).first); }
    iterator insert(const_iterator __h, _Val &&__v) { if constexpr (_Multi) return emplace_hint(__h, static_cast<_Val &&>(__v)); else return iterator(_M_insert(static_cast<_Val &&>(__v)).first); }
    template<class _Pr, enable_if_t<_Map && is_constructible_v<_Val, _Pr>, int> = 0> iterator insert(const_iterator __h, _Pr &&__v) { return emplace_hint(__h, static_cast<_Pr &&>(__v)); }
    template<class _It, __need_input<_It> = 0> void insert(_It __first, _It __last)
    {
        if constexpr (_Multi) { if (const size_t __more = _S_expect(__first, __last)) _M_room(__more); }
        for (; __first != __last; ++__first) {
            if constexpr (is_same_v<__iter_val<_It>, _Val>) _M_insert(*__first);
            else emplace(*__first);
        }
    }
    void insert(initializer_list<_Val> __l) { insert(__l.begin(), __l.end()); }

    iterator erase(const_iterator __i) noexcept
    {
        __hash_link *__p = __i._M_p, *__n = __p->_M_next;
        _M_i.__take_out(_M_i.__before(__p));
        _M_free(__p);
        return iterator(__n);
    }
    template<class _It, enable_if_t<_Map && is_same_v<_It, iterator>, int> = 0> iterator erase(_It __i) noexcept { return erase(const_iterator(__i)); }
    iterator erase(const_iterator __first, const_iterator __last) noexcept
    {
        if (__first == __last) return iterator(__last._M_p);
        for (__hash_link *__b = _M_i.__before(__first._M_p); __b->_M_next != __last._M_p; ) { __hash_link *__p = __b->_M_next; _M_i.__take_out(__b); _M_free(__p); }
        return iterator(__last._M_p);
    }
    size_t erase(const _Key &__k)
    {
        const size_t __n = _M_i._M_n;
        __hash_link *__p = _M_find(__k);
        erase(const_iterator(__p), const_iterator(_M_behind(__p)));
        return __n - _M_i._M_n;
    }
    void clear() noexcept { _M_free_all(); _M_i.__forget(); }
    void swap(__hash_table &__t) noexcept(_Nt::is_always_equal::value && is_nothrow_swappable_v<_Hash> && is_nothrow_swappable_v<_Eq>)
    {
        __hash_core __c;
        __c.__adopt(_M_i);
        _M_i.__adopt(__t._M_i);
        __t._M_i.__adopt(__c);
        std::__swap_adl(_M_i._M_h, __t._M_i._M_h);
        std::__swap_adl(_M_i._M_e, __t._M_i._M_e);
        std::__alloc_swap(static_cast<_Nal &>(_M_i), static_cast<_Nal &>(__t._M_i));
    }

    node_type extract(const_iterator __i) noexcept { _M_i.__take_out(_M_i.__before(__i._M_p)); return node_type(static_cast<_Node *>(__i._M_p), _M_i); }
    node_type extract(const _Key &__k) { __hash_link *__p = _M_find(__k); return __p ? extract(const_iterator(__p)) : node_type(); }
    conditional_t<_Multi, iterator, insert_return_type> insert(node_type &&__h)
    {
        if (!__h._M_p) {
            if constexpr (_Multi) return end();
            else return {end(), false, node_type()};
        }
        const size_t __c = _M_i._M_h(_S_key(__h._M_p));
        if constexpr (_Multi) { __hash_link *__p = _M_hang_multi(__h._M_p, __c, nullptr); __h._M_give(); return iterator(__p); }
        else {
            if (__hash_link *__p = _M_before(_S_key(__h._M_p), __c)) return {iterator(__p->_M_next), false, static_cast<node_type &&>(__h)};
            _M_room(1);
            return {iterator(_M_hang(__h._M_give(), __c)), true, node_type()};
        }
    }
    iterator insert(const_iterator, node_type &&__h)
    {
        if constexpr (_Multi) return insert(static_cast<node_type &&>(__h));
        else { insert_return_type __r = insert(static_cast<node_type &&>(__h)); if (__r.node) __h = static_cast<node_type &&>(__r.node); return __r.position; }
    }
    template<class _Hash2, class _Eq2, bool _Multi2> void merge(__hash_table<_Key, _Val, _Hash2, _Eq2, _Al, _Map, _Multi2> &__t)
    {
        if (static_cast<void *>(&__t) == static_cast<void *>(this)) return;
        __hash_link *__at = nullptr;                         /* equal ones keep their order */
        for (__hash_link *__p = __t._M_i._M_first._M_next; __p; ) {
            __hash_link *__n = __p->_M_next;
            const size_t __h = _M_i._M_h(_S_key(__p));
            if (_Multi || !_M_before(_S_key(__p), __h)) {
                _M_room(1);
                __t._M_i.__take_out(__t._M_i.__before(__p));
                if constexpr (_Multi) __at = _M_hang_multi(static_cast<__hash_base *>(__p), __h, __at);
                else _M_hang(static_cast<__hash_base *>(__p), __h);
            }
            __p = __n;
        }
    }
    template<class _Hash2, class _Eq2, bool _Multi2> void merge(__hash_table<_Key, _Val, _Hash2, _Eq2, _Al, _Map, _Multi2> &&__t) { merge(__t); }

    iterator find(const _Key &__k) { return iterator(_M_find(__k)); }
    const_iterator find(const _Key &__k) const { return const_iterator(_M_find(__k)); }
    size_t count(const _Key &__k) const { return _M_count_of(__k); }
    pair<iterator, iterator> equal_range(const _Key &__k) { __hash_link *__p = _M_find(__k); return {iterator(__p), iterator(_M_behind(__p))}; }
    pair<const_iterator, const_iterator> equal_range(const _Key &__k) const { __hash_link *__p = _M_find(__k); return {const_iterator(__p), const_iterator(_M_behind(__p))}; }
#ifdef _CXX20
    bool contains(const _Key &__k) const { return _M_find(__k) != nullptr; }
    template<class _Kt, class _H2 = _Hash, class _E2 = _Eq, __need_transparent2<_H2, _E2> = 0> bool contains(const _Kt &__k) const { return _M_find(__k) != nullptr; }
    template<class _Kt, class _H2 = _Hash, class _E2 = _Eq, __need_transparent2<_H2, _E2> = 0> iterator find(const _Kt &__k) { return iterator(_M_find(__k)); }
    template<class _Kt, class _H2 = _Hash, class _E2 = _Eq, __need_transparent2<_H2, _E2> = 0> const_iterator find(const _Kt &__k) const { return const_iterator(_M_find(__k)); }
    template<class _Kt, class _H2 = _Hash, class _E2 = _Eq, __need_transparent2<_H2, _E2> = 0> size_t count(const _Kt &__k) const { return _M_count_of(__k); }
    template<class _Kt, class _H2 = _Hash, class _E2 = _Eq, __need_transparent2<_H2, _E2> = 0> pair<iterator, iterator> equal_range(const _Kt &__k) { __hash_link *__p = _M_find(__k); return {iterator(__p), iterator(_M_behind(__p))}; }
    template<class _Kt, class _H2 = _Hash, class _E2 = _Eq, __need_transparent2<_H2, _E2> = 0> pair<const_iterator, const_iterator> equal_range(const _Kt &__k) const { __hash_link *__p = _M_find(__k); return {const_iterator(__p), const_iterator(_M_behind(__p))}; }
#endif

    size_t bucket_count() const noexcept { return _M_i._M_count; }
    size_t max_bucket_count() const noexcept { return size_t(-1) / 2 / sizeof(void *); }
    size_t bucket(const _Key &__k) const { return _M_i._M_h(__k) % _M_i._M_count; }
    local_iterator begin(size_t __b) { __hash_link *__p = _M_i._M_buckets[__b]; return local_iterator(__p ? __p->_M_next : nullptr, __b, _M_i._M_count); }
    const_local_iterator begin(size_t __b) const { return const_cast<__hash_table *>(this)->begin(__b); }
    const_local_iterator cbegin(size_t __b) const { return begin(__b); }
    local_iterator end(size_t) { return local_iterator(); }
    const_local_iterator end(size_t) const { return const_local_iterator(); }
    const_local_iterator cend(size_t) const { return const_local_iterator(); }
    size_t bucket_size(size_t __b) const { return std::distance(begin(__b), end(__b)); }
    float load_factor() const noexcept { return float(_M_i._M_n) / float(_M_i._M_count); }
    float max_load_factor() const noexcept { return _M_i._M_load; }
    void max_load_factor(float __z) { _M_i._M_load = __z; _M_i._M_most = 0; }
    void rehash(size_t __n)
    {
        const size_t __m = _M_i.__least(_M_i._M_n + 1), __most = _M_i._M_most;
        _CXX_TRY { _M_rehash(_M_i.__fit(__n < __m ? __m : __n)); } _CXX_CATCH_ALL { _M_i._M_most = __most; _CXX_RETHROW; }
    }
    void reserve(size_t __n) { rehash(_M_i.__least(__n)); }

    template<class _Pr> size_t __erase_if(_Pr &__p)
    {
        const size_t __n = _M_i._M_n;
        for (iterator __i = begin(); __i != end(); ) if (__p(*__i)) __i = erase(const_iterator(__i)); else ++__i;
        return __n - _M_i._M_n;
    }
    bool __same_as(const __hash_table &__t) const
    {
        if (size() != __t.size()) return false;
        for (const_iterator __i = begin(), __j; __i != end(); __i = __j) {
            const _Key &__k = std::__key_of<_Map>(*__i);
            __j = const_iterator(_M_behind(__i._M_p));
            const_iterator __a = __t.find(__k);
            if (__a == __t.end()) return false;
            if constexpr (!_Multi) { if (!(*__a == *__i)) return false; }
            else {                                           /* the same values, in any order */
                const const_iterator __b(__t._M_behind(__a._M_p));
                if (std::distance(__i, __j) != std::distance(__a, __b)) return false;
                for (const_iterator __x = __i; __x != __j; ++__x) {
                    size_t __here = 0, __there = 0;
                    for (const_iterator __y = __i; __y != __j; ++__y) __here += *__y == *__x;
                    for (const_iterator __y = __a; __y != __b; ++__y) __there += *__y == *__x;
                    if (__here != __there) return false;
                }
            }
        }
        return true;
    }
};
#define _CXX_HASH_OP template<class _Key, class _Val, class _Hash, class _Eq, class _Al, bool _Map, bool _Multi> bool operator
#define _CXX_HASH_ARGS (const __hash_table<_Key, _Val, _Hash, _Eq, _Al, _Map, _Multi> &__a, const __hash_table<_Key, _Val, _Hash, _Eq, _Al, _Map, _Multi> &__b)
_CXX_HASH_OP==_CXX_HASH_ARGS { return __a.__same_as(__b); }
#ifndef _CXX_SPACESHIP
_CXX_HASH_OP!=_CXX_HASH_ARGS { return !__a.__same_as(__b); }
#endif
#undef _CXX_HASH_OP
#undef _CXX_HASH_ARGS

/* the constructors, which are not inherited */
#define _CXX_HASH_MEMBERS(__name, __base) \
    __name() : __base(0, _Hash(), _Eq(), _Al()) {} \
    explicit __name(size_t __n, const _Hash &__h = _Hash(), const _Eq &__e = _Eq(), const _Al &__a = _Al()) : __base(__n, __h, __e, __a) {} \
    explicit __name(const _Al &__a) : __base(0, _Hash(), _Eq(), __a) {} \
    __name(size_t __n, const _Al &__a) : __base(__n, _Hash(), _Eq(), __a) {} \
    __name(size_t __n, const _Hash &__h, const _Al &__a) : __base(__n, __h, _Eq(), __a) {} \
    template<class _It, __need_input<_It> = 0> __name(_It __first, _It __last, size_t __n = 0, const _Hash &__h = _Hash(), const _Eq &__e = _Eq(), const _Al &__a = _Al()) : __base(0, __h, __e, __a) { this->_M_fill(__first, __last, __n); } \
    template<class _It, __need_input<_It> = 0> __name(_It __first, _It __last, size_t __n, const _Al &__a) : __base(0, _Hash(), _Eq(), __a) { this->_M_fill(__first, __last, __n); } \
    template<class _It, __need_input<_It> = 0> __name(_It __first, _It __last, size_t __n, const _Hash &__h, const _Al &__a) : __base(0, __h, _Eq(), __a) { this->_M_fill(__first, __last, __n); } \
    __name(initializer_list<value_type> __l, size_t __n = 0, const _Hash &__h = _Hash(), const _Eq &__e = _Eq(), const _Al &__a = _Al()) : __base(0, __h, __e, __a) { this->_M_fill(__l.begin(), __l.end(), __n); } \
    __name(initializer_list<value_type> __l, size_t __n, const _Al &__a) : __base(0, _Hash(), _Eq(), __a) { this->_M_fill(__l.begin(), __l.end(), __n); } \
    __name(initializer_list<value_type> __l, size_t __n, const _Hash &__h, const _Al &__a) : __base(0, __h, _Eq(), __a) { this->_M_fill(__l.begin(), __l.end(), __n); } \
    __name(const __name &) = default; \
    __name(__name &&) = default; \
    __name(const __name &__t, const __same_type_t<_Al> &__a) : __base(__t, __a) {} \
    __name(__name &&__t, const __same_type_t<_Al> &__a) : __base(static_cast<__base &&>(__t), __a) {} \
    ~__name() = default; \
    __name &operator=(const __name &) = default; \
    __name &operator=(__name &&) = default; \
    __name &operator=(initializer_list<value_type> __l) \
    { \
        this->clear(); \
        const size_t __n = this->_M_i.__least(__l.size()); \
        if (this->_M_i._M_count < __n) this->rehash(__n); \
        for (const value_type &__v : __l) this->insert(__v); \
        return *this; \
    }
/* for deduction guides: a hash function is not a number and not an allocator */
template<class _Hash, class _Eq, class _Al> using __need_hash = enable_if_t<!is_integral_v<_Hash> && !__is_alloc_v<_Hash> && !__is_alloc_v<_Eq> && __is_alloc_v<_Al>, int>;

}

#endif
