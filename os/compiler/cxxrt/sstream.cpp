/* sstream.cpp -- the buffer in a string.
 *
 * The string's whole size is room for writing; _M_high is the end of what was really written. */
#include <sstream>

namespace std {

template<class C, class T, class A> struct basic_stringbuf<C, T, A>::_Places { streamsize g, ge, p, pe, high; bool in, out; };

/* the areas for a string that is `n` long (its size may be more) */
template<class C, class T, class A> void basic_stringbuf<C, T, A>::_M_begin(size_t n)
{
    C *b = &_M_s[0];
    _M_high = b + n;
    if (_M_mode & ios_base::in) this->setg(b, b, _M_high); else this->setg(nullptr, nullptr, nullptr);
    if (_M_mode & ios_base::out) {
        this->setp(b, b + _M_s.size());
        if (_M_mode & (ios_base::ate | ios_base::app)) this->__pbump(static_cast<streamsize>(n));
    } else this->setp(nullptr, nullptr);
}
/* writing went further? */
template<class C, class T, class A> void basic_stringbuf<C, T, A>::_M_mark() const { if (this->pptr() && this->pptr() > _M_high) const_cast<basic_stringbuf *>(this)->_M_high = this->pptr(); }
template<class C, class T, class A> typename basic_stringbuf<C, T, A>::_Places basic_stringbuf<C, T, A>::_M_places() const
{
    _M_mark();
    const C *b = _M_s.data();
    _Places p = {0, 0, 0, 0, _M_high - b, this->gptr() != nullptr, this->pptr() != nullptr};
    if (p.in) { p.g = this->gptr() - b; p.ge = this->egptr() - b; }
    if (p.out) { p.p = this->pptr() - b; p.pe = this->epptr() - b; }
    return p;
}
template<class C, class T, class A> void basic_stringbuf<C, T, A>::_M_set(const _Places &p)
{
    C *b = &_M_s[0];
    _M_high = b + p.high;
    if (p.in) this->setg(b, b + p.g, b + p.ge); else this->setg(nullptr, nullptr, nullptr);
    if (p.out) { this->setp(b, b + p.pe); this->__pbump(p.p); } else this->setp(nullptr, nullptr);
}
template<class C, class T, class A> basic_stringbuf<C, T, A>::basic_stringbuf(ios_base::openmode m) : _M_mode(m) { if (m & ios_base::out) _M_s.resize(_M_s.capacity()); _M_begin(0); }
template<class C, class T, class A> basic_stringbuf<C, T, A>::basic_stringbuf(const __string_type &s, ios_base::openmode m) : _M_s(s), _M_mode(m) { const size_t n = _M_s.size(); if (m & ios_base::out) _M_s.resize(_M_s.capacity()); _M_begin(n); }
template<class C, class T, class A> basic_stringbuf<C, T, A>::basic_stringbuf(__string_type &&s, ios_base::openmode m) : _M_s(static_cast<__string_type &&>(s)), _M_mode(m) { const size_t n = _M_s.size(); if (m & ios_base::out) _M_s.resize(_M_s.capacity()); _M_begin(n); }
template<class C, class T, class A> basic_stringbuf<C, T, A>::basic_stringbuf(basic_stringbuf &&o) : basic_streambuf<C, T>(o), _M_mode(o._M_mode)
{
    const _Places p = o._M_places();
    _M_s = static_cast<__string_type &&>(o._M_s);
    _M_set(p);
    o._M_s.clear();
    if (o._M_mode & ios_base::out) o._M_s.resize(o._M_s.capacity());
    o._M_begin(0);
}
template<class C, class T, class A> basic_stringbuf<C, T, A> &basic_stringbuf<C, T, A>::operator=(basic_stringbuf &&o) { basic_stringbuf t(static_cast<basic_stringbuf &&>(o)); swap(t); return *this; }
template<class C, class T, class A> basic_stringbuf<C, T, A>::~basic_stringbuf() {}
template<class C, class T, class A> void basic_stringbuf<C, T, A>::swap(basic_stringbuf &o)
{
    const _Places p = _M_places(), q = o._M_places();
    basic_streambuf<C, T>::swap(o);
    _M_s.swap(o._M_s);
    const ios_base::openmode m = _M_mode;
    _M_mode = o._M_mode;
    o._M_mode = m;
    _M_set(q);
    o._M_set(p);
}
template<class C, class T, class A> basic_string_view<C, T> basic_stringbuf<C, T, A>::__view() const
{
    if (!(_M_mode & (ios_base::in | ios_base::out))) return {};
    _M_mark();
    return basic_string_view<C, T>(_M_s.data(), static_cast<size_t>(_M_high - _M_s.data()));
}
template<class C, class T, class A> basic_string<C, T, A> basic_stringbuf<C, T, A>::str() &&
{
    _M_s.resize(__view().size());
    __string_type r(static_cast<__string_type &&>(_M_s));
    str(__string_type());
    return r;
}
template<class C, class T, class A> void basic_stringbuf<C, T, A>::str(const __string_type &s) { str(__string_type(s)); }
template<class C, class T, class A> void basic_stringbuf<C, T, A>::str(__string_type &&s)
{
    const size_t n = s.size();
    _M_s = static_cast<__string_type &&>(s);
    if (_M_mode & ios_base::out) _M_s.resize(_M_s.capacity());
    _M_begin(n);
}
template<class C, class T, class A> typename T::int_type basic_stringbuf<C, T, A>::underflow()
{
    if (!(_M_mode & ios_base::in)) return T::eof();
    _M_mark();
    if (this->egptr() < _M_high) this->setg(this->eback(), this->gptr(), _M_high);
    return this->gptr() < this->egptr() ? T::to_int_type(*this->gptr()) : T::eof();
}
template<class C, class T, class A> streamsize basic_stringbuf<C, T, A>::showmanyc()
{
    if (!(_M_mode & ios_base::in)) return -1;
    _M_mark();
    if (this->egptr() < _M_high) this->setg(this->eback(), this->gptr(), _M_high);
    const streamsize n = this->egptr() - this->gptr();
    return n ? n : -1;
}
template<class C, class T, class A> typename T::int_type basic_stringbuf<C, T, A>::pbackfail(int_type c)
{
    if (this->eback() == this->gptr()) return T::eof();
    if (T::eq_int_type(c, T::eof())) { this->gbump(-1); return T::not_eof(c); }
    if (!T::eq(T::to_char_type(c), this->gptr()[-1]) && !(_M_mode & ios_base::out)) return T::eof();
    this->gbump(-1);
    *this->gptr() = T::to_char_type(c);
    return c;
}
template<class C, class T, class A> typename T::int_type basic_stringbuf<C, T, A>::overflow(int_type c)
{
    if (!(_M_mode & ios_base::out)) return T::eof();
    if (T::eq_int_type(c, T::eof())) return T::not_eof(c);
    if (this->pptr() == this->epptr()) {
        if (_M_s.size() == _M_s.max_size()) return T::eof();
        const _Places p = _M_places();
        size_t n = _M_s.size() * 2;
        if (n < 128) n = 128;
        if (n > _M_s.max_size()) n = _M_s.max_size();
        _M_s.resize(n);
        _M_s.resize(_M_s.capacity());
        _M_set(p);
        this->setp(&_M_s[0], &_M_s[0] + _M_s.size());
        this->__pbump(p.p);
    }
    *this->pptr() = T::to_char_type(c);
    this->pbump(1);
    return c;
}
template<class C, class T, class A> streamsize basic_stringbuf<C, T, A>::xsputn(const C *s, streamsize n)
{
    if (n > this->epptr() - this->pptr() && (_M_mode & ios_base::out) && n > 128) {       /* much at once: room for all of it */
        const _Places p = _M_places();
        const size_t need = static_cast<size_t>(p.p + n);
        if (need <= _M_s.max_size()) {
            _M_s.resize(need > _M_s.size() * 2 ? need : _M_s.size() * 2);
            _M_set(p);
            this->setp(&_M_s[0], &_M_s[0] + _M_s.size());
            this->__pbump(p.p);
        }
    }
    return basic_streambuf<C, T>::xsputn(s, n);
}
template<class C, class T, class A> typename T::pos_type basic_stringbuf<C, T, A>::seekoff(off_type off, ios_base::seekdir d, ios_base::openmode m)
{
    const bool in = (m & _M_mode & ios_base::in) != 0, out = (m & _M_mode & ios_base::out) != 0;
    if ((!in && !out) || (in && out && d == ios_base::cur)) return pos_type(off_type(-1));
    _M_mark();
    const off_type size = _M_high - _M_s.data();
    off_type from = d == ios_base::end ? size : d == ios_base::beg ? 0 : in ? this->gptr() - _M_s.data() : this->pptr() - _M_s.data();
    from += off;
    if (from < 0 || from > size) return pos_type(off_type(-1));
    C *b = &_M_s[0];
    if (in) this->setg(b, b + from, _M_high);
    if (out) { this->setp(b, b + _M_s.size()); this->__pbump(from); }
    return pos_type(from);
}
template<class C, class T, class A> typename T::pos_type basic_stringbuf<C, T, A>::seekpos(pos_type p, ios_base::openmode m) { return seekoff(off_type(p), ios_base::beg, m); }

template class basic_stringbuf<char>;
template class basic_stringbuf<wchar_t>;

}
