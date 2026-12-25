/* cxx/streamiter.h -- istream_iterator and ostream_iterator */
#ifndef _CXX_STREAMITER_H
#define _CXX_STREAMITER_H

#include <iosfwd>
#include <cxx/iter.h>

namespace std {

template<class _Tp, class _Ch = char, class _Tr = char_traits<_Ch>, class _Di = ptrdiff_t> class istream_iterator {
    basic_istream<_Ch, _Tr> *_M_s;                              /* null: the end */
    _Tp _M_v;
    void _M_read() { if (_M_s && !(*_M_s >> _M_v)) _M_s = nullptr; }
public:
    using iterator_category = input_iterator_tag;
    using value_type = _Tp;
    using difference_type = _Di;
    using pointer = const _Tp *;
    using reference = const _Tp &;
    using char_type = _Ch;
    using traits_type = _Tr;
    using istream_type = basic_istream<_Ch, _Tr>;
    constexpr istream_iterator() : _M_s(nullptr), _M_v() {}
    istream_iterator(istream_type &__s) : _M_s(std::addressof(__s)), _M_v() { _M_read(); }
    istream_iterator(const istream_iterator &) = default;
    istream_iterator &operator=(const istream_iterator &) = default;
    const _Tp &operator*() const { return _M_v; }
    const _Tp *operator->() const { return std::addressof(_M_v); }
    istream_iterator &operator++() { _M_read(); return *this; }
    istream_iterator operator++(int) { istream_iterator __t(*this); _M_read(); return __t; }
    friend bool operator==(const istream_iterator &__a, const istream_iterator &__b) { return __a._M_s == __b._M_s; }
#ifdef _CXX20
    constexpr istream_iterator(default_sentinel_t) : _M_s(nullptr), _M_v() {}
    friend bool operator==(const istream_iterator &__a, default_sentinel_t) { return !__a._M_s; }
#else
    friend bool operator!=(const istream_iterator &__a, const istream_iterator &__b) { return __a._M_s != __b._M_s; }
#endif
};

template<class _Tp, class _Ch = char, class _Tr = char_traits<_Ch>> class ostream_iterator : public __output_iter {
    basic_ostream<_Ch, _Tr> *_M_s;
    const _Ch *_M_after;
public:
    using char_type = _Ch;
    using traits_type = _Tr;
    using ostream_type = basic_ostream<_Ch, _Tr>;
    ostream_iterator(ostream_type &__s) : _M_s(std::addressof(__s)), _M_after(nullptr) {}
    ostream_iterator(ostream_type &__s, const _Ch *__after) : _M_s(std::addressof(__s)), _M_after(__after) {}
    ostream_iterator &operator=(const _Tp &__v) { *_M_s << __v; if (_M_after) *_M_s << _M_after; return *this; }
    ostream_iterator &operator*() { return *this; }
    ostream_iterator &operator++() { return *this; }
    ostream_iterator &operator++(int) { return *this; }
};

}

#endif
