/* ios.cpp -- ios_base, basic_ios and basic_streambuf */
#include <ios>
#include <streambuf>
#include <ostream>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

namespace std {

namespace {
struct Streams : error_category {
    const char *name() const noexcept override { return "iostream"; }
    string message(int v) const override { return v == int(io_errc::stream) ? "iostream error" : "unknown error"; }
};
union Room { Streams s; Room() : s() {} ~Room() {} };
}
const error_category &iostream_category() noexcept { static Room c; return c.s; }
ios_base::failure::~failure() noexcept {}
void __throw_ios_failure(const char *why) { throw ios_base::failure(why); }

/* ------------------------------------------------------------------ ios_base */
struct ios_base::_Extra {
    struct Call { event_callback f; int i; Call *next; } *calls = nullptr;
    struct Word { long i; void *p; } *w = nullptr;
    int n = 0;
    Word none = {0, nullptr};
    _Extra() {}
    _Extra(const _Extra &o)
    {
        Call **to = &calls;
        for (const Call *c = o.calls; c; c = c->next) { *to = new Call{c->f, c->i, nullptr}; to = &(*to)->next; }
        if (o.n) { w = new Word[o.n]; n = o.n; for (int k = 0; k < n; k++) w[k] = o.w[k]; }
    }
    ~_Extra() { while (calls) { Call *c = calls; calls = c->next; delete c; } delete[] w; }
    Word *at(int k)
    {
        if (k < 0) return nullptr;
        if (k >= n) {
            const int m = k + 4;
            Word *v = new (nothrow) Word[m]();
            if (!v) return nullptr;
            for (int j = 0; j < n; j++) v[j] = w[j];
            delete[] w;
            w = v;
            n = m;
        }
        return w + k;
    }
};
ios_base::ios_base() : _M_flags(skipws | dec), _M_state(goodbit), _M_except(goodbit), _M_width(0), _M_prec(6), _M_x(nullptr) {}
ios_base::~ios_base() { _M_tell(erase_event); delete _M_x; }
void ios_base::_M_tell(event e) { if (_M_x) for (_Extra::Call *c = _M_x->calls; c; c = c->next) c->f(e, *this, c->i); }
void ios_base::_M_fail(const char *why) const { throw failure(why); }
void ios_base::_M_copy_base(const ios_base &o)
{
    if (this == &o) return;
    _Extra *x = o._M_x ? new _Extra(*o._M_x) : nullptr;
    _M_tell(erase_event);
    delete _M_x;
    _M_x = x;
    _M_flags = o._M_flags;
    _M_width = o._M_width;
    _M_prec = o._M_prec;
    _M_loc = o._M_loc;
}
void ios_base::_M_take_base(ios_base &o) noexcept
{
    _M_flags = o._M_flags;
    _M_state = o._M_state;
    _M_except = o._M_except;
    _M_width = o._M_width;
    _M_prec = o._M_prec;
    _M_loc = o._M_loc;
    delete _M_x;
    _M_x = o._M_x;
    o._M_x = nullptr;
}
template<class T> static void exchange2(T &a, T &b) { T t = a; a = b; b = t; }
void ios_base::_M_swap_base(ios_base &o) noexcept
{
    exchange2(_M_flags, o._M_flags);
    exchange2(_M_state, o._M_state);
    exchange2(_M_except, o._M_except);
    exchange2(_M_width, o._M_width);
    exchange2(_M_prec, o._M_prec);
    exchange2(_M_loc, o._M_loc);
    exchange2(_M_x, o._M_x);
}
locale ios_base::imbue(const locale &l) { locale o(_M_loc); _M_loc = l; _M_tell(imbue_event); return o; }
int ios_base::xalloc() { static int last; return __atomic_fetch_add(&last, 1, __ATOMIC_RELAXED) + 4; }
long &ios_base::iword(int k)
{
    if (!_M_x) _M_x = new _Extra;
    if (_Extra::Word *w = _M_x->at(k)) return w->i;
    _M_state |= badbit;
    if (_M_except & badbit) _M_fail("ios_base::iword");
    return _M_x->none.i = 0;
}
void *&ios_base::pword(int k)
{
    if (!_M_x) _M_x = new _Extra;
    if (_Extra::Word *w = _M_x->at(k)) return w->p;
    _M_state |= badbit;
    if (_M_except & badbit) _M_fail("ios_base::pword");
    return _M_x->none.p = nullptr;
}
void ios_base::register_callback(event_callback f, int i) { if (!_M_x) _M_x = new _Extra; _M_x->calls = new _Extra::Call{f, i, _M_x->calls}; }

/* ------------------------------------------------------------------ basic_ios */
template<class C, class T> basic_ios<C, T>::~basic_ios() {}
template<class C, class T> void basic_ios<C, T>::init(basic_streambuf<C, T> *b)
{
    _M_flags = skipws | dec;
    _M_width = 0;
    _M_prec = 6;
    _M_except = goodbit;
    _M_state = b ? goodbit : badbit;
    _M_loc = locale();
    _M_buf = b;
    _M_tie = nullptr;
    _M_fill = widen(' ');
}
template<class C, class T> void basic_ios<C, T>::clear(iostate s)
{
    if (!_M_buf) s |= badbit;
    _M_state = s;
    if (_M_except & s) _M_fail("basic_ios::clear");
}
template<class C, class T> basic_ios<C, T> &basic_ios<C, T>::copyfmt(const basic_ios &o)
{
    if (this != &o) {
        _M_copy_base(o);
        _M_tie = o._M_tie;
        _M_fill = o._M_fill;
        _M_tell(copyfmt_event);
        exceptions(o._M_except);
    }
    return *this;
}
template<class C, class T> locale basic_ios<C, T>::imbue(const locale &l) { locale o(ios_base::imbue(l)); if (_M_buf) _M_buf->pubimbue(l); return o; }
template<class C, class T> void basic_ios<C, T>::move(basic_ios &o)
{
    _M_take_base(o);
    _M_buf = nullptr;
    _M_tie = o._M_tie;
    o._M_tie = nullptr;
    _M_fill = o._M_fill;
}
template<class C, class T> void basic_ios<C, T>::swap(basic_ios &o) noexcept { _M_swap_base(o); exchange2(_M_tie, o._M_tie); exchange2(_M_fill, o._M_fill); }
template<class C, class T> char basic_ios<C, T>::_M_narrow(C c, char d) const
{
    if constexpr (sizeof(C) == 1) return static_cast<char>(c);
    else { const int n = wctob(c); return n == EOF ? d : static_cast<char>(n); }
}
template class basic_ios<char>;
template class basic_ios<wchar_t>;

/* ------------------------------------------------------------------ basic_streambuf */
template<class C, class T> basic_streambuf<C, T>::basic_streambuf() : _M_gb(nullptr), _M_g(nullptr), _M_ge(nullptr), _M_pb(nullptr), _M_p(nullptr), _M_pe(nullptr) {}
template<class C, class T> basic_streambuf<C, T>::basic_streambuf(const basic_streambuf &) = default;
template<class C, class T> basic_streambuf<C, T> &basic_streambuf<C, T>::operator=(const basic_streambuf &) = default;
template<class C, class T> basic_streambuf<C, T>::~basic_streambuf() {}
template<class C, class T> void basic_streambuf<C, T>::swap(basic_streambuf &o)
{
    exchange2(_M_gb, o._M_gb);
    exchange2(_M_g, o._M_g);
    exchange2(_M_ge, o._M_ge);
    exchange2(_M_pb, o._M_pb);
    exchange2(_M_p, o._M_p);
    exchange2(_M_pe, o._M_pe);
    exchange2(_M_l, o._M_l);
}
template<class C, class T> void basic_streambuf<C, T>::imbue(const locale &) {}
template<class C, class T> basic_streambuf<C, T> *basic_streambuf<C, T>::setbuf(C *, streamsize) { return this; }
template<class C, class T> typename T::pos_type basic_streambuf<C, T>::seekoff(off_type, ios_base::seekdir, ios_base::openmode) { return pos_type(off_type(-1)); }
template<class C, class T> typename T::pos_type basic_streambuf<C, T>::seekpos(pos_type, ios_base::openmode) { return pos_type(off_type(-1)); }
template<class C, class T> int basic_streambuf<C, T>::sync() { return 0; }
template<class C, class T> streamsize basic_streambuf<C, T>::showmanyc() { return 0; }
template<class C, class T> streamsize basic_streambuf<C, T>::xsgetn(C *s, streamsize n)
{
    streamsize k = 0;
    while (k < n) {
        const streamsize have = _M_ge - _M_g;
        if (have > 0) {
            const streamsize m = have < n - k ? have : n - k;
            T::copy(s + k, _M_g, static_cast<size_t>(m));
            _M_g += m;
            k += m;
        } else {
            const int_type c = uflow();
            if (T::eq_int_type(c, T::eof())) break;
            s[k++] = T::to_char_type(c);
        }
    }
    return k;
}
template<class C, class T> typename T::int_type basic_streambuf<C, T>::underflow() { return T::eof(); }
template<class C, class T> typename T::int_type basic_streambuf<C, T>::uflow() { if (T::eq_int_type(underflow(), T::eof())) return T::eof(); return T::to_int_type(*_M_g++); }
template<class C, class T> typename T::int_type basic_streambuf<C, T>::pbackfail(int_type) { return T::eof(); }
template<class C, class T> streamsize basic_streambuf<C, T>::xsputn(const C *s, streamsize n)
{
    streamsize k = 0;
    while (k < n) {
        const streamsize room = _M_pe - _M_p;
        if (room > 0) {
            const streamsize m = room < n - k ? room : n - k;
            T::copy(_M_p, s + k, static_cast<size_t>(m));
            _M_p += m;
            k += m;
        } else {
            if (T::eq_int_type(overflow(T::to_int_type(s[k])), T::eof())) break;
            k++;
        }
    }
    return k;
}
template<class C, class T> typename T::int_type basic_streambuf<C, T>::overflow(int_type) { return T::eof(); }
template class basic_streambuf<char>;
template class basic_streambuf<wchar_t>;

}
