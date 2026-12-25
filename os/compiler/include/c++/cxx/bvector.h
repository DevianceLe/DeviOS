/* cxx/bvector.h -- vector<bool>: one bit per element (part of <vector>) */
#ifndef _CXX_BVECTOR_H
#define _CXX_BVECTOR_H

#include <cxx/alloc.h>
#include <cxx/hash.h>

namespace std {

class __bit_ref {
    unsigned long *_M_p, _M_mask;
public:
    _CXX20C __bit_ref(unsigned long *__p, unsigned long __m) noexcept : _M_p(__p), _M_mask(__m) {}
    __bit_ref(const __bit_ref &) = default;
    _CXX20C operator bool() const noexcept { return (*_M_p & _M_mask) != 0; }
    _CXX20C __bit_ref &operator=(bool __v) noexcept { if (__v) *_M_p |= _M_mask; else *_M_p &= ~_M_mask; return *this; }
    _CXX20C __bit_ref &operator=(const __bit_ref &__r) noexcept { return *this = bool(__r); }
    _CXX20C const __bit_ref &operator=(bool __v) const noexcept { if (__v) *_M_p |= _M_mask; else *_M_p &= ~_M_mask; return *this; }
    _CXX20C bool operator==(const __bit_ref &__r) const noexcept { return bool(*this) == bool(__r); }
    _CXX20C bool operator<(const __bit_ref &__r) const noexcept { return !bool(*this) && bool(__r); }
    _CXX20C void flip() noexcept { *_M_p ^= _M_mask; }
};
inline _CXX20C void swap(__bit_ref __a, __bit_ref __b) noexcept { bool __t = __a; __a = bool(__b); __b = __t; }
inline _CXX20C void swap(__bit_ref __a, bool &__b) noexcept { bool __t = __a; __a = __b; __b = __t; }
inline _CXX20C void swap(bool &__a, __bit_ref __b) noexcept { bool __t = __a; __a = __b; __b = __t; }

template<bool _Const> class __bit_iter {
    unsigned long *_M_p;
    unsigned _M_i;                                           /* 0 .. 63 */
    template<class, class> friend class vector;
    template<bool> friend class __bit_iter;
public:
    using iterator_category = random_access_iterator_tag;
    using value_type = bool;
    using difference_type = ptrdiff_t;
    using reference = conditional_t<_Const, bool, __bit_ref>;
    using pointer = conditional_t<_Const, const bool *, __bit_ref *>;
    _CXX20C __bit_iter() noexcept : _M_p(nullptr), _M_i(0) {}
    _CXX20C __bit_iter(unsigned long *__p, unsigned __i) noexcept : _M_p(__p), _M_i(__i) {}
    template<bool _Other, enable_if_t<_Const && !_Other, int> = 0> _CXX20C __bit_iter(const __bit_iter<_Other> &__o) noexcept : _M_p(__o._M_p), _M_i(__o._M_i) {}
    _CXX20C reference operator*() const noexcept { if constexpr (_Const) return (*_M_p >> _M_i) & 1; else return __bit_ref(_M_p, 1ul << _M_i); }
    _CXX20C reference operator[](ptrdiff_t __n) const noexcept { return *(*this + __n); }
    _CXX20C __bit_iter &operator++() noexcept { if (++_M_i == 64) { _M_i = 0; ++_M_p; } return *this; }
    _CXX20C __bit_iter operator++(int) noexcept { __bit_iter __t = *this; ++*this; return __t; }
    _CXX20C __bit_iter &operator--() noexcept { if (_M_i-- == 0) { _M_i = 63; --_M_p; } return *this; }
    _CXX20C __bit_iter operator--(int) noexcept { __bit_iter __t = *this; --*this; return __t; }
    _CXX20C __bit_iter &operator+=(ptrdiff_t __n) noexcept { __n += _M_i; _M_p += __n >> 6; _M_i = unsigned(__n & 63); return *this; }
    _CXX20C __bit_iter &operator-=(ptrdiff_t __n) noexcept { return *this += -__n; }
    _CXX20C __bit_iter operator+(ptrdiff_t __n) const noexcept { __bit_iter __t = *this; __t += __n; return __t; }
    _CXX20C __bit_iter operator-(ptrdiff_t __n) const noexcept { __bit_iter __t = *this; __t += -__n; return __t; }
    friend _CXX20C __bit_iter operator+(ptrdiff_t __n, const __bit_iter &__i) noexcept { return __i + __n; }
    friend _CXX20C ptrdiff_t operator-(const __bit_iter &__a, const __bit_iter &__b) noexcept { return (__a._M_p - __b._M_p) * 64 + ptrdiff_t(__a._M_i) - ptrdiff_t(__b._M_i); }
    friend _CXX20C bool operator==(const __bit_iter &__a, const __bit_iter &__b) noexcept { return __a._M_p == __b._M_p && __a._M_i == __b._M_i; }
#ifdef _CXX_SPACESHIP
    friend _CXX20C strong_ordering operator<=>(const __bit_iter &__a, const __bit_iter &__b) noexcept { return __a._M_p == __b._M_p ? __a._M_i <=> __b._M_i : __a._M_p <=> __b._M_p; }
#else
    friend _CXX20C bool operator!=(const __bit_iter &__a, const __bit_iter &__b) noexcept { return !(__a == __b); }
    friend _CXX20C bool operator<(const __bit_iter &__a, const __bit_iter &__b) noexcept { return __a._M_p < __b._M_p || (__a._M_p == __b._M_p && __a._M_i < __b._M_i); }
    friend _CXX20C bool operator>(const __bit_iter &__a, const __bit_iter &__b) noexcept { return __b < __a; }
    friend _CXX20C bool operator<=(const __bit_iter &__a, const __bit_iter &__b) noexcept { return !(__b < __a); }
    friend _CXX20C bool operator>=(const __bit_iter &__a, const __bit_iter &__b) noexcept { return !(__a < __b); }
#endif
};

template<class _Al> class vector<bool, _Al> {
    using _Wal = __rebind_to<_Al, unsigned long>;
    using _Wt = allocator_traits<_Wal>;
    struct _Impl : _Wal {
        unsigned long *_M_p;
        size_t _M_n, _M_words;                               /* bits in use, words of memory */
        _CXX20C explicit _Impl(const _Wal &__a) noexcept : _Wal(__a), _M_p(nullptr), _M_n(0), _M_words(0) {}
        _CXX20C ~_Impl() { if (_M_p) _Wt::deallocate(*this, _M_p, _M_words); }
    } _M_i;
    static _CXX20C size_t _M_words_for(size_t __bits) noexcept { return (__bits + 63) / 64; }
    _CXX20C void _M_take(vector &__v) noexcept
    {
        _M_i._M_p = __v._M_i._M_p; _M_i._M_n = __v._M_i._M_n; _M_i._M_words = __v._M_i._M_words;
        __v._M_i._M_p = nullptr; __v._M_i._M_n = __v._M_i._M_words = 0;
    }
    _CXX20C void _M_memory(size_t __bits)                    /* moves the bits to memory for this many */
    {
        if (__bits > max_size()) std::__throw_length_error("std::vector<bool>: too many elements");
        const size_t __w = _M_words_for(__bits), __used = _M_words_for(_M_i._M_n);
        unsigned long *__p = _Wt::allocate(_M_i, __w);
        for (size_t __k = 0; __k < __w; ++__k) _CXX_CONSTRUCT(__p + __k, __k < __used ? _M_i._M_p[__k] : 0ul);
        if (_M_i._M_p) _Wt::deallocate(_M_i, _M_i._M_p, _M_i._M_words);
        _M_i._M_p = __p;
        _M_i._M_words = __w;
    }
    _CXX20C void _M_need(size_t __more)
    {
        const size_t __n = _M_i._M_n;
        if (__n + __more > _M_i._M_words * 64) _M_memory(__n + (__n > __more ? __n : __more));
    }
    _CXX20C void _M_fill(size_t __from, size_t __to, bool __v) noexcept
    {
        for (; __from < __to && (__from & 63); ++__from) (*this)[__from] = __v;
        for (; __from + 64 <= __to; __from += 64) _M_i._M_p[__from / 64] = __v ? ~0ul : 0ul;
        for (; __from < __to; ++__from) (*this)[__from] = __v;
    }
    _CXX20C void _M_gap(size_t __at, size_t __n)             /* __n free places at __at */
    {
        _M_need(__n);
        const size_t __old = _M_i._M_n;
        _M_i._M_n += __n;
        for (size_t __k = __old; __k > __at; --__k) (*this)[__k - 1 + __n] = bool((*this)[__k - 1]);
    }
public:
    using value_type = bool;
    using allocator_type = _Al;
    using size_type = size_t;
    using difference_type = ptrdiff_t;
    using reference = __bit_ref;
    using const_reference = bool;
    using pointer = __bit_ref *;
    using const_pointer = const bool *;
    using iterator = __bit_iter<false>;
    using const_iterator = __bit_iter<true>;
    using reverse_iterator = std::reverse_iterator<iterator>;
    using const_reverse_iterator = std::reverse_iterator<const_iterator>;

    _CXX20C vector() noexcept : _M_i(_Wal(_Al())) {}
    _CXX20C explicit vector(const _Al &__a) noexcept : _M_i(_Wal(__a)) {}
    _CXX20C explicit vector(size_t __n, const _Al &__a = _Al()) : vector(__n, false, __a) {}
    _CXX20C vector(size_t __n, bool __v, const _Al &__a = _Al()) : vector(__a) { assign(__n, __v); }
    template<class _It, __need_input<_It> = 0> _CXX20C vector(_It __first, _It __last, const _Al &__a = _Al()) : vector(__a) { assign(__first, __last); }
    _CXX20C vector(initializer_list<bool> __l, const _Al &__a = _Al()) : vector(__a) { assign(__l.begin(), __l.end()); }
    _CXX20C vector(const vector &__v) : vector(__v, _Al(_Wt::select_on_container_copy_construction(__v._M_i))) {}
    _CXX20C vector(vector &&__v) noexcept : _M_i(__v._M_i) { _M_take(__v); }
    _CXX20C vector(const vector &__v, const __same_type_t<_Al> &__a) : vector(__a) { *this = __v; }
    _CXX20C vector(vector &&__v, const __same_type_t<_Al> &__a) : vector(__a) { if (_Al(__v._M_i) == __a) _M_take(__v); else *this = __v; }
    _CXX20C ~vector() {}
    _CXX20C vector &operator=(const vector &__v)
    {
        if (this != &__v) {
            _M_i._M_n = 0;
            if (__v._M_i._M_n > _M_i._M_words * 64) _M_memory(__v._M_i._M_n);
            _M_i._M_n = __v._M_i._M_n;
            for (size_t __k = 0; __k < _M_words_for(_M_i._M_n); ++__k) _M_i._M_p[__k] = __v._M_i._M_p[__k];
        }
        return *this;
    }
    _CXX20C vector &operator=(vector &&__v) noexcept { vector __t(static_cast<vector &&>(__v)); swap(__t); return *this; }
    _CXX20C vector &operator=(initializer_list<bool> __l) { assign(__l.begin(), __l.end()); return *this; }
    _CXX20C void assign(size_t __n, bool __v) { _M_i._M_n = 0; if (__n > _M_i._M_words * 64) _M_memory(__n); _M_i._M_n = __n; _M_fill(0, __n, __v); }
    template<class _It, __need_input<_It> = 0> _CXX20C void assign(_It __first, _It __last)
    {
        _M_i._M_n = 0;
        if constexpr (__iter_is<_It, forward_iterator_tag>) { const size_t __n = std::distance(__first, __last); if (__n > _M_i._M_words * 64) _M_memory(__n); }
        for (; __first != __last; ++__first) push_back(*__first);
    }
    _CXX20C void assign(initializer_list<bool> __l) { assign(__l.begin(), __l.end()); }
    _CXX20C _Al get_allocator() const noexcept { return _Al(static_cast<const _Wal &>(_M_i)); }

    _CXX20C iterator begin() noexcept { return iterator(_M_i._M_p, 0); }
    _CXX20C const_iterator begin() const noexcept { return const_iterator(_M_i._M_p, 0); }
    _CXX20C iterator end() noexcept { return iterator(_M_i._M_p + _M_i._M_n / 64, unsigned(_M_i._M_n % 64)); }
    _CXX20C const_iterator end() const noexcept { return const_iterator(_M_i._M_p + _M_i._M_n / 64, unsigned(_M_i._M_n % 64)); }
    _CXX20C const_iterator cbegin() const noexcept { return begin(); }
    _CXX20C const_iterator cend() const noexcept { return end(); }
    _CXX20C reverse_iterator rbegin() noexcept { return reverse_iterator(end()); }
    _CXX20C const_reverse_iterator rbegin() const noexcept { return const_reverse_iterator(end()); }
    _CXX20C reverse_iterator rend() noexcept { return reverse_iterator(begin()); }
    _CXX20C const_reverse_iterator rend() const noexcept { return const_reverse_iterator(begin()); }
    _CXX20C const_reverse_iterator crbegin() const noexcept { return const_reverse_iterator(end()); }
    _CXX20C const_reverse_iterator crend() const noexcept { return const_reverse_iterator(begin()); }

    _CXX20C size_t size() const noexcept { return _M_i._M_n; }
    _CXX20C size_t max_size() const noexcept { return size_t(-1) / 2 - 63; }
    _CXX20C size_t capacity() const noexcept { return _M_i._M_words * 64; }
    [[nodiscard]] _CXX20C bool empty() const noexcept { return _M_i._M_n == 0; }
    _CXX20C void reserve(size_t __n) { if (__n > max_size()) std::__throw_length_error("std::vector<bool>::reserve: too many elements"); if (__n > capacity()) _M_memory(__n); }
    _CXX20C void shrink_to_fit() { if (_M_words_for(_M_i._M_n) < _M_i._M_words) { if (_M_i._M_n) _M_memory(_M_i._M_n); else { vector __t(get_allocator()); swap(__t); } } }
    _CXX20C void resize(size_t __n, bool __v = false)
    {
        const size_t __old = _M_i._M_n;
        if (__n > __old) { _M_need(__n - __old); _M_i._M_n = __n; _M_fill(__old, __n, __v); }
        else _M_i._M_n = __n;
    }
    _CXX20C reference operator[](size_t __n) noexcept { return __bit_ref(_M_i._M_p + __n / 64, 1ul << (__n % 64)); }
    _CXX20C bool operator[](size_t __n) const noexcept { return (_M_i._M_p[__n / 64] >> (__n % 64)) & 1; }
    _CXX20C reference at(size_t __n) { if (__n >= size()) std::__throw_out_of_range_at("std::vector<bool>::at", __n, size()); return (*this)[__n]; }
    _CXX20C bool at(size_t __n) const { if (__n >= size()) std::__throw_out_of_range_at("std::vector<bool>::at", __n, size()); return (*this)[__n]; }
    _CXX20C reference front() noexcept { return (*this)[0]; }
    _CXX20C bool front() const noexcept { return (*this)[0]; }
    _CXX20C reference back() noexcept { return (*this)[_M_i._M_n - 1]; }
    _CXX20C bool back() const noexcept { return (*this)[_M_i._M_n - 1]; }

    _CXX20C void push_back(bool __v) { if (_M_i._M_n == _M_i._M_words * 64) _M_need(1); (*this)[_M_i._M_n++] = __v; }
    template<class... _Args> _CXX20C reference emplace_back(_Args &&...__args) { push_back(bool(static_cast<_Args &&>(__args)...)); return back(); }
    _CXX20C void pop_back() noexcept { --_M_i._M_n; }
    _CXX20C iterator insert(const_iterator __pos, bool __v) { const size_t __at = __pos - cbegin(); _M_gap(__at, 1); (*this)[__at] = __v; return begin() + __at; }
    template<class... _Args> _CXX20C iterator emplace(const_iterator __pos, _Args &&...__args) { return insert(__pos, bool(static_cast<_Args &&>(__args)...)); }
    _CXX20C iterator insert(const_iterator __pos, size_t __n, bool __v) { const size_t __at = __pos - cbegin(); _M_gap(__at, __n); _M_fill(__at, __at + __n, __v); return begin() + __at; }
    template<class _It, __need_input<_It> = 0> _CXX20C iterator insert(const_iterator __pos, _It __first, _It __last)
    {
        const size_t __at = __pos - cbegin();
        vector __t(__first, __last, get_allocator());
        _M_gap(__at, __t.size());
        for (size_t __k = 0; __k < __t.size(); ++__k) (*this)[__at + __k] = bool(__t[__k]);
        return begin() + __at;
    }
    _CXX20C iterator insert(const_iterator __pos, initializer_list<bool> __l) { return insert(__pos, __l.begin(), __l.end()); }
    _CXX20C iterator erase(const_iterator __pos) { return erase(__pos, __pos + 1); }
    _CXX20C iterator erase(const_iterator __first, const_iterator __last)
    {
        const size_t __at = __first - cbegin(), __n = __last - __first;
        if (__n) { for (size_t __k = __at + __n; __k < _M_i._M_n; ++__k) (*this)[__k - __n] = bool((*this)[__k]); _M_i._M_n -= __n; }
        return begin() + __at;
    }
    _CXX20C void clear() noexcept { _M_i._M_n = 0; }
    _CXX20C void flip() noexcept { for (size_t __k = 0; __k < _M_words_for(_M_i._M_n); ++__k) _M_i._M_p[__k] = ~_M_i._M_p[__k]; }
    _CXX20C void swap(vector &__v) noexcept
    {
        std::swap(_M_i._M_p, __v._M_i._M_p);
        std::swap(_M_i._M_n, __v._M_i._M_n);
        std::swap(_M_i._M_words, __v._M_i._M_words);
        std::__alloc_swap(static_cast<_Wal &>(_M_i), static_cast<_Wal &>(__v._M_i));
    }
    static _CXX20C void swap(reference __a, reference __b) noexcept { bool __t = __a; __a = bool(__b); __b = __t; }

    _CXX20C bool __same(const vector &__v) const noexcept
    {
        if (_M_i._M_n != __v._M_i._M_n) return false;
        const size_t __w = _M_i._M_n / 64;
        for (size_t __k = 0; __k < __w; ++__k) if (_M_i._M_p[__k] != __v._M_i._M_p[__k]) return false;
        return !(_M_i._M_n % 64) || !((_M_i._M_p[__w] ^ __v._M_i._M_p[__w]) << (64 - _M_i._M_n % 64));
    }
    size_t __hash() const noexcept
    {
        size_t __h = _M_i._M_n;
        for (size_t __k = 0; __k < _M_i._M_n / 64; ++__k) __h = std::__hash_more(__h, _M_i._M_p[__k]);
        return _M_i._M_n % 64 ? std::__hash_more(__h, _M_i._M_p[_M_i._M_n / 64] << (64 - _M_i._M_n % 64)) : __h;
    }
};
template<class _Al> _CXX20C bool operator==(const vector<bool, _Al> &__a, const vector<bool, _Al> &__b) noexcept { return __a.__same(__b); }
template<class _Al> struct hash<vector<bool, _Al>> { size_t operator()(const vector<bool, _Al> &__v) const noexcept { return __v.__hash(); } };

}

#endif
