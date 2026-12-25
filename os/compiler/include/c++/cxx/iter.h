/* cxx/iter.h -- iterators: tags, traits, the array iterator of vector and string, reverse and move
 * iterators, inserters, begin and end (part of <iterator>; every container needs it) */
#ifndef _CXX_ITER_H
#define _CXX_ITER_H

#include <cxx/move.h>
#include <initializer_list>
#include <cxx/cmp3.h>

namespace std {

struct input_iterator_tag {};
struct output_iterator_tag {};
struct forward_iterator_tag : input_iterator_tag {};
struct bidirectional_iterator_tag : forward_iterator_tag {};
struct random_access_iterator_tag : bidirectional_iterator_tag {};
#ifdef _CXX20
struct contiguous_iterator_tag : random_access_iterator_tag {};
struct default_sentinel_t {};           /* the end of something that knows its own end */
inline constexpr default_sentinel_t default_sentinel{};
struct unreachable_sentinel_t {         /* an end that never comes */
    template<class _It> friend constexpr bool operator==(unreachable_sentinel_t, const _It &) noexcept { return false; }
};
inline constexpr unreachable_sentinel_t unreachable_sentinel{};
#endif

template<class _Cat, class _Tp, class _Dist = ptrdiff_t, class _Ptr = _Tp *, class _Ref = _Tp &> struct iterator {
    using iterator_category = _Cat;
    using value_type = _Tp;
    using difference_type = _Dist;
    using pointer = _Ptr;
    using reference = _Ref;
};

/* ------------------------------------------------------------------ iterator_traits */
template<class _It, class = void> struct __iter_ptr { using type = void; };
template<class _It> struct __iter_ptr<_It, void_t<typename _It::pointer>> { using type = typename _It::pointer; };
template<class _It, class = void> struct __iter_traits {};
template<class _It> struct __iter_traits<_It, void_t<typename _It::iterator_category, typename _It::value_type, typename _It::difference_type, typename _It::reference>> {
    using iterator_category = typename _It::iterator_category;
    using value_type = typename _It::value_type;
    using difference_type = typename _It::difference_type;
    using pointer = typename __iter_ptr<_It>::type;
    using reference = typename _It::reference;
};
#ifdef _CXX20
/* an iterator that only says what C++20 wants (value_type and difference_type): the rest follows from what it can do */
template<class _Tp> struct incrementable_traits;
template<class _Tp> struct indirectly_readable_traits;
template<class _It> concept __named = requires { typename _It::iterator_category; typename _It::value_type; typename _It::difference_type; typename _It::reference; };
template<class _It> concept __readable17 = requires(_It &__i) { *__i; ++__i; *__i++; __i == __i; typename incrementable_traits<_It>::difference_type; typename indirectly_readable_traits<_It>::value_type;
    typename common_reference_t<decltype(*__i) &&, typename indirectly_readable_traits<_It>::value_type &>; };
template<class _It, class _Ref> constexpr auto __category_of()
{
    if constexpr (requires { typename _It::iterator_category; }) return typename _It::iterator_category();
    else if constexpr (!is_reference_v<_Ref> || !requires(_It __i) { _It(); requires is_same_v<decltype(__i++), _It>; }) return input_iterator_tag();
    else if constexpr (!requires(_It __i) { --__i; __i--; }) return forward_iterator_tag();
    else if constexpr (!requires(_It __i, typename incrementable_traits<_It>::difference_type __n) { __i += __n; __i + __n; __n + __i; __i -= __n; __i - __n; __i - __i; __i[__n]; __i < __i; }) return bidirectional_iterator_tag();
    else return random_access_iterator_tag();
}
template<class _It> requires (!__named<_It> && __readable17<_It>) struct __iter_traits<_It, void> {
    using value_type = typename indirectly_readable_traits<_It>::value_type;
    using difference_type = typename incrementable_traits<_It>::difference_type;
    using pointer = typename __iter_ptr<_It>::type;
    using reference = decltype(*std::declval<_It &>());
    using iterator_category = decltype(std::__category_of<_It, reference>());
};
#endif
template<class _It> struct iterator_traits : __iter_traits<_It> {
#ifdef _CXX20
    using __plain = void;               /* nobody has specialized it */
#endif
};
#ifdef _CXX20
template<class _Tp> requires is_object_v<_Tp>
#else
template<class _Tp>
#endif
struct iterator_traits<_Tp *> {
    using iterator_category = random_access_iterator_tag;
#ifdef _CXX20
    using iterator_concept = contiguous_iterator_tag;
#endif
    using value_type = remove_cv_t<_Tp>;
    using difference_type = ptrdiff_t;
    using pointer = _Tp *;
    using reference = _Tp &;
};
#ifdef _CXX20
/* C++20 asks these; a program may specialize the two structures for its own iterators */
template<class _Tp> struct incrementable_traits {};
template<class _Tp> requires is_object_v<_Tp> struct incrementable_traits<_Tp *> { using difference_type = ptrdiff_t; };
template<class _Tp> struct incrementable_traits<const _Tp> : incrementable_traits<_Tp> {};
template<class _Tp> requires requires { typename _Tp::difference_type; } struct incrementable_traits<_Tp> { using difference_type = typename _Tp::difference_type; };
template<class _Tp> requires (is_integral_v<_Tp> && !is_same_v<_Tp, bool>) struct incrementable_traits<_Tp> { using difference_type = make_signed_t<_Tp>; };
template<class _Tp> struct indirectly_readable_traits {};
template<class _Tp> requires is_object_v<_Tp> struct indirectly_readable_traits<_Tp *> { using value_type = remove_cv_t<_Tp>; };
template<class _Tp> requires is_array_v<_Tp> struct indirectly_readable_traits<_Tp> { using value_type = remove_cv_t<remove_extent_t<_Tp>>; };
template<class _Tp> struct indirectly_readable_traits<const _Tp> : indirectly_readable_traits<_Tp> {};
template<class _Tp> requires requires { typename _Tp::value_type; } struct indirectly_readable_traits<_Tp> { using value_type = remove_cv_t<typename _Tp::value_type>; };
template<class _Tp> requires (requires { typename _Tp::element_type; } && !requires { typename _Tp::value_type; }) struct indirectly_readable_traits<_Tp> { using value_type = remove_cv_t<typename _Tp::element_type>; };
template<class _It> struct __iter20 : incrementable_traits<_It>, indirectly_readable_traits<_It> {};
template<class _It> requires requires { typename iterator_traits<_It>::iterator_category; } struct __iter20<_It> : iterator_traits<_It> {};
template<class _It> using iter_difference_t = typename __iter20<remove_cvref_t<_It>>::difference_type;
template<class _It> using iter_value_t = typename __iter20<remove_cvref_t<_It>>::value_type;
template<class _It> using iter_reference_t = decltype(*std::declval<_It &>());
#endif
template<class _It> using __iter_cat = typename iterator_traits<_It>::iterator_category;
template<class _It> using __iter_val = typename iterator_traits<_It>::value_type;
template<class _It> using __iter_ref = typename iterator_traits<_It>::reference;
template<class _It> using __iter_diff = typename iterator_traits<_It>::difference_type;
/* what it can do: in C++20 it may say more (iterator_concept) than its category promises to older programs */
template<class _It, class = void> struct __iter_can { using type = __iter_cat<_It>; };
#ifdef _CXX20
template<class _It> struct __iter_can<_It, void_t<typename _It::iterator_concept>> { using type = typename _It::iterator_concept; };
#endif
/* is it an iterator with at least this category? */
template<class _It, class _Cat, class = void> inline constexpr bool __iter_is = false;
template<class _It, class _Cat> inline constexpr bool __iter_is<_It, _Cat, void_t<__iter_cat<_It>>> = is_convertible_v<typename __iter_can<_It>::type, _Cat>;
template<class _It> using __need_input = enable_if_t<__iter_is<_It, input_iterator_tag>, int>;       /* for templates that take (first, last) */

/* ------------------------------------------------------------------ moving along */
template<class _It, class _Dist> constexpr void advance(_It &__i, _Dist __n)
{
    __iter_diff<_It> __d = __n;
    if constexpr (__iter_is<_It, random_access_iterator_tag>) __i += __d;
    else {
        for (; __d > 0; --__d) ++__i;
        if constexpr (__iter_is<_It, bidirectional_iterator_tag>) for (; __d < 0; ++__d) --__i;
    }
}
template<class _It> constexpr __iter_diff<_It> distance(_It __first, _It __last)
{
    if constexpr (__iter_is<_It, random_access_iterator_tag>) return __last - __first;
    else {
        __iter_diff<_It> __n = 0;
        for (; __first != __last; ++__first) ++__n;
        return __n;
    }
}
template<class _It> constexpr _It next(_It __i, __iter_diff<_It> __n = 1) { std::advance(__i, __n); return __i; }
template<class _It> constexpr _It prev(_It __i, __iter_diff<_It> __n = 1) { std::advance(__i, -__n); return __i; }

/* ------------------------------------------------------------------ the iterator of vector, string, array, span: a pointer in a class */
template<class _Tp> class __wrap_iter {
    _Tp *_M_p;
public:
    using iterator_category = random_access_iterator_tag;
#ifdef _CXX20
    using iterator_concept = contiguous_iterator_tag;
    using element_type = _Tp;
#endif
    using value_type = remove_cv_t<_Tp>;
    using difference_type = ptrdiff_t;
    using pointer = _Tp *;
    using reference = _Tp &;
    constexpr __wrap_iter() noexcept : _M_p(nullptr) {}
    constexpr explicit __wrap_iter(_Tp *__p) noexcept : _M_p(__p) {}
    template<class _Up, enable_if_t<is_same_v<const _Up, _Tp>, int> = 0> constexpr __wrap_iter(const __wrap_iter<_Up> &__i) noexcept : _M_p(__i.base()) {}
    constexpr _Tp *base() const noexcept { return _M_p; }
    constexpr _Tp &operator*() const noexcept { return *_M_p; }
    constexpr _Tp *operator->() const noexcept { return _M_p; }
    constexpr _Tp &operator[](ptrdiff_t __n) const noexcept { return _M_p[__n]; }
    constexpr __wrap_iter &operator++() noexcept { ++_M_p; return *this; }
    constexpr __wrap_iter operator++(int) noexcept { return __wrap_iter(_M_p++); }
    constexpr __wrap_iter &operator--() noexcept { --_M_p; return *this; }
    constexpr __wrap_iter operator--(int) noexcept { return __wrap_iter(_M_p--); }
    constexpr __wrap_iter &operator+=(ptrdiff_t __n) noexcept { _M_p += __n; return *this; }
    constexpr __wrap_iter &operator-=(ptrdiff_t __n) noexcept { _M_p -= __n; return *this; }
    constexpr __wrap_iter operator+(ptrdiff_t __n) const noexcept { return __wrap_iter(_M_p + __n); }
    constexpr __wrap_iter operator-(ptrdiff_t __n) const noexcept { return __wrap_iter(_M_p - __n); }
    /* friends, so that one side may be the iterator that only reads: it converts */
    friend constexpr ptrdiff_t operator-(const __wrap_iter &__a, const __wrap_iter &__b) noexcept { return __a._M_p - __b._M_p; }
    friend constexpr bool operator==(const __wrap_iter &__a, const __wrap_iter &__b) noexcept { return __a._M_p == __b._M_p; }
#ifdef _CXX_SPACESHIP
    friend constexpr strong_ordering operator<=>(const __wrap_iter &__a, const __wrap_iter &__b) noexcept { return __a._M_p <=> __b._M_p; }
#else
    friend constexpr bool operator!=(const __wrap_iter &__a, const __wrap_iter &__b) noexcept { return __a._M_p != __b._M_p; }
    friend constexpr bool operator<(const __wrap_iter &__a, const __wrap_iter &__b) noexcept { return __a._M_p < __b._M_p; }
    friend constexpr bool operator>(const __wrap_iter &__a, const __wrap_iter &__b) noexcept { return __a._M_p > __b._M_p; }
    friend constexpr bool operator<=(const __wrap_iter &__a, const __wrap_iter &__b) noexcept { return __a._M_p <= __b._M_p; }
    friend constexpr bool operator>=(const __wrap_iter &__a, const __wrap_iter &__b) noexcept { return __a._M_p >= __b._M_p; }
#endif
};
template<class _Tp> constexpr __wrap_iter<_Tp> operator+(ptrdiff_t __n, __wrap_iter<_Tp> __i) noexcept { return __i + __n; }

/* algorithms work on the pointer inside: __base takes it out, __rebase puts the result back */
template<class _It> constexpr _It __base(_It __i) { return __i; }
template<class _Tp> constexpr _Tp *__base(__wrap_iter<_Tp> __i) noexcept { return __i.base(); }
template<class _It> constexpr _It __rebase(const _It &, _It __i) { return __i; }
template<class _Tp> constexpr __wrap_iter<_Tp> __rebase(const __wrap_iter<_Tp> &, _Tp *__p) noexcept { return __wrap_iter<_Tp>(__p); }

/* ------------------------------------------------------------------ backwards */
template<class _It> class reverse_iterator {
protected:
    _It current;
public:
    using iterator_type = _It;
    using iterator_category = __iter_cat<_It>;
#ifdef _CXX20
    using iterator_concept = conditional_t<__iter_is<_It, random_access_iterator_tag>, random_access_iterator_tag, bidirectional_iterator_tag>;
#endif
    using value_type = __iter_val<_It>;
    using difference_type = __iter_diff<_It>;
    using pointer = typename iterator_traits<_It>::pointer;
    using reference = __iter_ref<_It>;
    constexpr reverse_iterator() : current() {}
    constexpr explicit reverse_iterator(_It __i) : current(static_cast<_It &&>(__i)) {}
    template<class _Up, enable_if_t<!is_same_v<_Up, _It> && is_convertible_v<const _Up &, _It>, int> = 0>
    constexpr reverse_iterator(const reverse_iterator<_Up> &__r) : current(__r.base()) {}
    template<class _Up, enable_if_t<!is_same_v<_Up, _It> && is_convertible_v<const _Up &, _It>, int> = 0>
    constexpr reverse_iterator &operator=(const reverse_iterator<_Up> &__r) { current = __r.base(); return *this; }
    constexpr _It base() const { return current; }
    constexpr reference operator*() const { _It __t = current; return *--__t; }
    constexpr pointer operator->() const
    {
        _It __t = current;
        --__t;
        if constexpr (is_pointer_v<_It>) return __t; else return __t.operator->();
    }
    constexpr reference operator[](difference_type __n) const { return *(*this + __n); }
    constexpr reverse_iterator &operator++() { --current; return *this; }
    constexpr reverse_iterator operator++(int) { reverse_iterator __t = *this; --current; return __t; }
    constexpr reverse_iterator &operator--() { ++current; return *this; }
    constexpr reverse_iterator operator--(int) { reverse_iterator __t = *this; ++current; return __t; }
    constexpr reverse_iterator &operator+=(difference_type __n) { current -= __n; return *this; }
    constexpr reverse_iterator &operator-=(difference_type __n) { current += __n; return *this; }
    constexpr reverse_iterator operator+(difference_type __n) const { return reverse_iterator(current - __n); }
    constexpr reverse_iterator operator-(difference_type __n) const { return reverse_iterator(current + __n); }
};
template<class _It> constexpr reverse_iterator<_It> operator+(__iter_diff<_It> __n, const reverse_iterator<_It> &__i) { return __i + __n; }
template<class _Ia, class _Ib> constexpr auto operator-(const reverse_iterator<_Ia> &__a, const reverse_iterator<_Ib> &__b) -> decltype(__b.base() - __a.base()) { return __b.base() - __a.base(); }
template<class _Ia, class _Ib> constexpr bool operator==(const reverse_iterator<_Ia> &__a, const reverse_iterator<_Ib> &__b) { return __a.base() == __b.base(); }
template<class _Ia, class _Ib> constexpr bool operator!=(const reverse_iterator<_Ia> &__a, const reverse_iterator<_Ib> &__b) { return __a.base() != __b.base(); }
template<class _Ia, class _Ib> constexpr bool operator<(const reverse_iterator<_Ia> &__a, const reverse_iterator<_Ib> &__b) { return __a.base() > __b.base(); }
template<class _Ia, class _Ib> constexpr bool operator>(const reverse_iterator<_Ia> &__a, const reverse_iterator<_Ib> &__b) { return __a.base() < __b.base(); }
template<class _Ia, class _Ib> constexpr bool operator<=(const reverse_iterator<_Ia> &__a, const reverse_iterator<_Ib> &__b) { return __a.base() >= __b.base(); }
template<class _Ia, class _Ib> constexpr bool operator>=(const reverse_iterator<_Ia> &__a, const reverse_iterator<_Ib> &__b) { return __a.base() <= __b.base(); }
#ifdef _CXX_SPACESHIP
template<class _Ia, class _Ib> constexpr auto operator<=>(const reverse_iterator<_Ia> &__a, const reverse_iterator<_Ib> &__b) -> decltype(__b.base() <=> __a.base()) { return __b.base() <=> __a.base(); }
#endif
template<class _It> constexpr reverse_iterator<_It> make_reverse_iterator(_It __i) { return reverse_iterator<_It>(static_cast<_It &&>(__i)); }

/* ------------------------------------------------------------------ *i gives an rvalue */
template<class _It> class move_iterator {
    _It _M_i;
public:
    using iterator_type = _It;
#ifdef _CXX20
    using iterator_category = __iter_cat<_It>;
    using iterator_concept = conditional_t<__iter_is<_It, random_access_iterator_tag>, random_access_iterator_tag, typename __iter_can<_It>::type>;
#else
    using iterator_category = __iter_cat<_It>;
#endif
    using value_type = __iter_val<_It>;
    using difference_type = __iter_diff<_It>;
    using pointer = _It;
    using reference = conditional_t<is_reference_v<__iter_ref<_It>>, remove_reference_t<__iter_ref<_It>> &&, __iter_ref<_It>>;
    constexpr move_iterator() : _M_i() {}
    constexpr explicit move_iterator(_It __i) : _M_i(static_cast<_It &&>(__i)) {}
    template<class _Up, enable_if_t<!is_same_v<_Up, _It> && is_convertible_v<const _Up &, _It>, int> = 0>
    constexpr move_iterator(const move_iterator<_Up> &__m) : _M_i(__m.base()) {}
    constexpr const _It &base() const & noexcept { return _M_i; }
    constexpr _It base() && { return static_cast<_It &&>(_M_i); }
    constexpr reference operator*() const { return static_cast<reference>(*_M_i); }
    constexpr pointer operator->() const { return _M_i; }
    constexpr reference operator[](difference_type __n) const { return static_cast<reference>(_M_i[__n]); }
    constexpr move_iterator &operator++() { ++_M_i; return *this; }
    constexpr move_iterator operator++(int) { move_iterator __t = *this; ++_M_i; return __t; }
    constexpr move_iterator &operator--() { --_M_i; return *this; }
    constexpr move_iterator operator--(int) { move_iterator __t = *this; --_M_i; return __t; }
    constexpr move_iterator &operator+=(difference_type __n) { _M_i += __n; return *this; }
    constexpr move_iterator &operator-=(difference_type __n) { _M_i -= __n; return *this; }
    constexpr move_iterator operator+(difference_type __n) const { return move_iterator(_M_i + __n); }
    constexpr move_iterator operator-(difference_type __n) const { return move_iterator(_M_i - __n); }
};
template<class _It> constexpr move_iterator<_It> operator+(__iter_diff<_It> __n, const move_iterator<_It> &__i) { return __i + __n; }
template<class _Ia, class _Ib> constexpr auto operator-(const move_iterator<_Ia> &__a, const move_iterator<_Ib> &__b) -> decltype(__a.base() - __b.base()) { return __a.base() - __b.base(); }
template<class _Ia, class _Ib> constexpr bool operator==(const move_iterator<_Ia> &__a, const move_iterator<_Ib> &__b) { return __a.base() == __b.base(); }
template<class _Ia, class _Ib> constexpr bool operator!=(const move_iterator<_Ia> &__a, const move_iterator<_Ib> &__b) { return !(__a.base() == __b.base()); }
template<class _Ia, class _Ib> constexpr bool operator<(const move_iterator<_Ia> &__a, const move_iterator<_Ib> &__b) { return __a.base() < __b.base(); }
template<class _Ia, class _Ib> constexpr bool operator>(const move_iterator<_Ia> &__a, const move_iterator<_Ib> &__b) { return __b.base() < __a.base(); }
template<class _Ia, class _Ib> constexpr bool operator<=(const move_iterator<_Ia> &__a, const move_iterator<_Ib> &__b) { return !(__b.base() < __a.base()); }
template<class _Ia, class _Ib> constexpr bool operator>=(const move_iterator<_Ia> &__a, const move_iterator<_Ib> &__b) { return !(__a.base() < __b.base()); }
#ifdef _CXX_SPACESHIP
template<class _Ia, class _Ib> constexpr auto operator<=>(const move_iterator<_Ia> &__a, const move_iterator<_Ib> &__b) -> decltype(__a.base() <=> __b.base()) { return __a.base() <=> __b.base(); }
#endif
template<class _It> constexpr move_iterator<_It> make_move_iterator(_It __i) { return move_iterator<_It>(static_cast<_It &&>(__i)); }
/* moving plain values is copying them */
template<class _It> constexpr auto __base(move_iterator<_It> __i)
{
    if constexpr (is_trivially_copyable_v<__iter_val<_It>>) return std::__base(__i.base());
    else return __i;
}

/* ------------------------------------------------------------------ assignment that inserts */
struct __output_iter {
    using iterator_category = output_iterator_tag;
    using value_type = void;
#ifdef _CXX20
    using difference_type = ptrdiff_t;
#else
    using difference_type = void;
#endif
    using pointer = void;
    using reference = void;
};
template<class _Cont> class back_insert_iterator : public __output_iter {
protected:
    _Cont *container;
public:
    using container_type = _Cont;
    constexpr explicit back_insert_iterator(_Cont &__c) : container(__builtin_addressof(__c)) {}
    constexpr back_insert_iterator &operator=(const typename _Cont::value_type &__v) { container->push_back(__v); return *this; }
    constexpr back_insert_iterator &operator=(typename _Cont::value_type &&__v) { container->push_back(static_cast<typename _Cont::value_type &&>(__v)); return *this; }
    constexpr back_insert_iterator &operator*() { return *this; }
    constexpr back_insert_iterator &operator++() { return *this; }
    constexpr back_insert_iterator operator++(int) { return *this; }
};
template<class _Cont> constexpr back_insert_iterator<_Cont> back_inserter(_Cont &__c) { return back_insert_iterator<_Cont>(__c); }
template<class _Cont> class front_insert_iterator : public __output_iter {
protected:
    _Cont *container;
public:
    using container_type = _Cont;
    constexpr explicit front_insert_iterator(_Cont &__c) : container(__builtin_addressof(__c)) {}
    constexpr front_insert_iterator &operator=(const typename _Cont::value_type &__v) { container->push_front(__v); return *this; }
    constexpr front_insert_iterator &operator=(typename _Cont::value_type &&__v) { container->push_front(static_cast<typename _Cont::value_type &&>(__v)); return *this; }
    constexpr front_insert_iterator &operator*() { return *this; }
    constexpr front_insert_iterator &operator++() { return *this; }
    constexpr front_insert_iterator operator++(int) { return *this; }
};
template<class _Cont> constexpr front_insert_iterator<_Cont> front_inserter(_Cont &__c) { return front_insert_iterator<_Cont>(__c); }
template<class _Cont> class insert_iterator : public __output_iter {
protected:
    _Cont *container;
    typename _Cont::iterator iter;
public:
    using container_type = _Cont;
    constexpr insert_iterator(_Cont &__c, typename _Cont::iterator __i) : container(__builtin_addressof(__c)), iter(__i) {}
    constexpr insert_iterator &operator=(const typename _Cont::value_type &__v) { iter = container->insert(iter, __v); ++iter; return *this; }
    constexpr insert_iterator &operator=(typename _Cont::value_type &&__v) { iter = container->insert(iter, static_cast<typename _Cont::value_type &&>(__v)); ++iter; return *this; }
    constexpr insert_iterator &operator*() { return *this; }
    constexpr insert_iterator &operator++() { return *this; }
    constexpr insert_iterator &operator++(int) { return *this; }
};
template<class _Cont> constexpr insert_iterator<_Cont> inserter(_Cont &__c, typename _Cont::iterator __i) { return insert_iterator<_Cont>(__c, __i); }

/* ------------------------------------------------------------------ begin, end, size ... of containers and arrays */
template<class _Cont> constexpr auto begin(_Cont &__c) -> decltype(__c.begin()) { return __c.begin(); }
template<class _Cont> constexpr auto begin(const _Cont &__c) -> decltype(__c.begin()) { return __c.begin(); }
template<class _Cont> constexpr auto end(_Cont &__c) -> decltype(__c.end()) { return __c.end(); }
template<class _Cont> constexpr auto end(const _Cont &__c) -> decltype(__c.end()) { return __c.end(); }
template<class _Tp, size_t __n> constexpr _Tp *begin(_Tp (&__a)[__n]) noexcept { return __a; }
template<class _Tp, size_t __n> constexpr _Tp *end(_Tp (&__a)[__n]) noexcept { return __a + __n; }
template<class _Cont> constexpr auto cbegin(const _Cont &__c) noexcept(noexcept(std::begin(__c))) -> decltype(std::begin(__c)) { return std::begin(__c); }
template<class _Cont> constexpr auto cend(const _Cont &__c) noexcept(noexcept(std::end(__c))) -> decltype(std::end(__c)) { return std::end(__c); }
template<class _Cont> constexpr auto rbegin(_Cont &__c) -> decltype(__c.rbegin()) { return __c.rbegin(); }
template<class _Cont> constexpr auto rbegin(const _Cont &__c) -> decltype(__c.rbegin()) { return __c.rbegin(); }
template<class _Cont> constexpr auto rend(_Cont &__c) -> decltype(__c.rend()) { return __c.rend(); }
template<class _Cont> constexpr auto rend(const _Cont &__c) -> decltype(__c.rend()) { return __c.rend(); }
template<class _Tp, size_t __n> constexpr reverse_iterator<_Tp *> rbegin(_Tp (&__a)[__n]) noexcept { return reverse_iterator<_Tp *>(__a + __n); }
template<class _Tp, size_t __n> constexpr reverse_iterator<_Tp *> rend(_Tp (&__a)[__n]) noexcept { return reverse_iterator<_Tp *>(__a); }
template<class _Tp> constexpr reverse_iterator<const _Tp *> rbegin(initializer_list<_Tp> __l) noexcept { return reverse_iterator<const _Tp *>(__l.end()); }
template<class _Tp> constexpr reverse_iterator<const _Tp *> rend(initializer_list<_Tp> __l) noexcept { return reverse_iterator<const _Tp *>(__l.begin()); }
template<class _Cont> constexpr auto crbegin(const _Cont &__c) -> decltype(std::rbegin(__c)) { return std::rbegin(__c); }
template<class _Cont> constexpr auto crend(const _Cont &__c) -> decltype(std::rend(__c)) { return std::rend(__c); }
template<class _Cont> constexpr auto size(const _Cont &__c) -> decltype(__c.size()) { return __c.size(); }
template<class _Tp, size_t __n> constexpr size_t size(const _Tp (&)[__n]) noexcept { return __n; }
template<class _Cont> [[nodiscard]] constexpr auto empty(const _Cont &__c) -> decltype(__c.empty()) { return __c.empty(); }
template<class _Tp, size_t __n> [[nodiscard]] constexpr bool empty(const _Tp (&)[__n]) noexcept { return false; }
template<class _Ep> [[nodiscard]] constexpr bool empty(initializer_list<_Ep> __l) noexcept { return __l.size() == 0; }
template<class _Cont> constexpr auto data(_Cont &__c) -> decltype(__c.data()) { return __c.data(); }
template<class _Cont> constexpr auto data(const _Cont &__c) -> decltype(__c.data()) { return __c.data(); }
template<class _Tp, size_t __n> constexpr _Tp *data(_Tp (&__a)[__n]) noexcept { return __a; }
template<class _Ep> constexpr const _Ep *data(initializer_list<_Ep> __l) noexcept { return __l.begin(); }
#ifdef _CXX20
template<class _Cont> constexpr auto ssize(const _Cont &__c) -> common_type_t<ptrdiff_t, make_signed_t<decltype(__c.size())>> { return static_cast<common_type_t<ptrdiff_t, make_signed_t<decltype(__c.size())>>>(__c.size()); }
template<class _Tp, ptrdiff_t __n> constexpr ptrdiff_t ssize(const _Tp (&)[__n]) noexcept { return __n; }
#endif

}

#endif
