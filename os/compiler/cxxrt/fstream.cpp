/* fstream.cpp -- the buffer in front of a file.
 *
 * One buffer serves both directions: either the get area is in use (then the file stands behind what was read into
 * it) or the put area (then the file stands where its first character goes).  The first place of the buffer is kept
 * for one character that can be put back. */
#include <fstream>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

namespace std {

static const streamsize usual_size = 8192;

struct __file_conv { char b[4096]; int n = 0, at = 0; };

/* one character out of UTF-8: its bytes, 0: not all there, -1: wrong */
static int get8(const char *f, int n, wchar_t &c)
{
    const unsigned char a = static_cast<unsigned char>(*f);
    if (a < 0x80) { c = a; return 1; }
    const int len = a >= 0xc2 && a < 0xe0 ? 2 : a >= 0xe0 && a < 0xf0 ? 3 : a >= 0xf0 && a < 0xf5 ? 4 : 0;
    if (!len) return -1;
    unsigned v = a & (0x7fu >> len);
    for (int i = 1; i < len; i++) {
        if (i >= n) return 0;
        const unsigned char b = static_cast<unsigned char>(f[i]);
        if ((b & 0xc0) != 0x80) return -1;
        v = v << 6 | (b & 0x3fu);
    }
    if ((len == 3 && v < 0x800) || (len == 4 && (v < 0x10000 || v > 0x10ffff)) || (v >= 0xd800 && v < 0xe000)) return -1;
    c = static_cast<wchar_t>(v);
    return len;
}
static int put8(wchar_t w, char *t)
{
    unsigned c = static_cast<unsigned>(w);
    if (c > 0x10ffff || (c >= 0xd800 && c < 0xe000)) return -1;
    const int n = c < 0x80 ? 1 : c < 0x800 ? 2 : c < 0x10000 ? 3 : 4;
    if (n == 1) { *t = static_cast<char>(c); return 1; }
    for (int i = n - 1; i > 0; i--) { t[i] = static_cast<char>(0x80 | (c & 0x3f)); c >>= 6; }
    *t = static_cast<char>((0xff00u >> n) | c);
    return n;
}
static bool write_all(int fd, const char *s, size_t n)
{
    while (n) {
        const ssize_t k = ::write(fd, s, n);
        if (k < 0) { if (errno == EINTR) continue; return false; }
        s += k;
        n -= static_cast<size_t>(k);
    }
    return true;
}
static ssize_t read_some(int fd, char *s, size_t n) { for (;;) { const ssize_t k = ::read(fd, s, n); if (k >= 0 || errno != EINTR) return k; } }

template<class C, class T> basic_filebuf<C, T>::basic_filebuf() : _M_fd(-1), _M_mode(0), _M_buf(nullptr), _M_size(usual_size), _M_own(false), _M_writing(false), _M_one(), _M_cv(nullptr) {}
template<class C, class T> basic_filebuf<C, T>::basic_filebuf(basic_filebuf &&o) : basic_filebuf() { swap(o); }
template<class C, class T> basic_filebuf<C, T> &basic_filebuf<C, T>::operator=(basic_filebuf &&o) { close(); basic_filebuf t(static_cast<basic_filebuf &&>(o)); swap(t); return *this; }
template<class C, class T> basic_filebuf<C, T>::~basic_filebuf()
{
    try { close(); } catch (...) {}
    if (_M_own) delete[] _M_buf;
    delete _M_cv;
}
template<class T> static void exchange2(T &a, T &b) { T t = a; a = b; b = t; }
template<class C, class T> void basic_filebuf<C, T>::swap(basic_filebuf &o)
{
    basic_streambuf<C, T>::swap(o);
    exchange2(_M_fd, o._M_fd);
    exchange2(_M_mode, o._M_mode);
    exchange2(_M_buf, o._M_buf);
    exchange2(_M_size, o._M_size);
    exchange2(_M_own, o._M_own);
    exchange2(_M_writing, o._M_writing);
    exchange2(_M_one[0], o._M_one[0]);
    exchange2(_M_one[1], o._M_one[1]);
    exchange2(_M_cv, o._M_cv);
    /* pointers into _M_one stay with the object */
    for (basic_filebuf *b : {this, &o}) {
        basic_filebuf *other = b == this ? &o : this;
        if (b->_M_buf == other->_M_one) {
            const streamsize g = b->gptr() - b->eback(), ge = b->egptr() - b->eback(), at = b->eback() - other->_M_one;
            const bool in = b->gptr() != nullptr;
            b->_M_buf = b->_M_one;
            if (in) b->setg(b->_M_one + at, b->_M_one + at + g, b->_M_one + at + ge);
        }
    }
}
template<class C, class T> void basic_filebuf<C, T>::_M_room()
{
    if (_M_buf) return;
    if (_M_size <= 1) { _M_buf = _M_one; _M_size = 1; }
    else { _M_buf = new C[static_cast<size_t>(_M_size) + 1]; _M_own = true; }
}
template<class C, class T> basic_filebuf<C, T> *basic_filebuf<C, T>::open(const char *name, ios_base::openmode m)
{
    if (_M_fd >= 0) return nullptr;
    const ios_base::openmode k = m & (ios_base::in | ios_base::out | ios_base::trunc | ios_base::app);
    int fl;
    switch (k) {
    case ios_base::in: fl = O_RDONLY; break;
    case ios_base::out: case ios_base::out | ios_base::trunc: fl = O_WRONLY | O_CREAT | O_TRUNC; break;
    case ios_base::app: case ios_base::out | ios_base::app: fl = O_WRONLY | O_CREAT | O_APPEND; break;
    case ios_base::in | ios_base::out: fl = O_RDWR; break;
    case ios_base::in | ios_base::out | ios_base::trunc: fl = O_RDWR | O_CREAT | O_TRUNC; break;
    case ios_base::in | ios_base::app: case ios_base::in | ios_base::out | ios_base::app: fl = O_RDWR | O_CREAT | O_APPEND; break;
    default: return nullptr;
    }
    if (m & 64) { if (!(fl & O_TRUNC)) return nullptr; fl |= O_EXCL; }           /* noreplace */
    int fd;
    do fd = ::open(name, fl | O_CLOEXEC, 0666); while (fd < 0 && errno == EINTR);
    if (fd < 0) return nullptr;
    if ((m & ios_base::ate) && ::lseek(fd, 0, SEEK_END) < 0) { ::close(fd); return nullptr; }
    _M_fd = fd;
    _M_mode = m & ios_base::app ? m | ios_base::out : m;
    _M_writing = false;
    this->setg(nullptr, nullptr, nullptr);
    this->setp(nullptr, nullptr);
    if (_M_cv) _M_cv->n = _M_cv->at = 0;
    return this;
}
template<class C, class T> basic_filebuf<C, T> *basic_filebuf<C, T>::close()
{
    if (_M_fd < 0) return nullptr;
    bool good = true;
    try { good = _M_empty_out(); } catch (...) { good = false; }
    if (::close(_M_fd) < 0 && errno != EINTR) good = false;
    _M_fd = -1;
    _M_mode = 0;
    _M_writing = false;
    this->setg(nullptr, nullptr, nullptr);
    this->setp(nullptr, nullptr);
    return good ? this : nullptr;
}
template<class C, class T> bool basic_filebuf<C, T>::_M_write(const C *s, streamsize n)
{
    if constexpr (sizeof(C) == 1) return write_all(_M_fd, s, static_cast<size_t>(n));
    else {
        char out[1024];
        int k = 0;
        for (streamsize i = 0; i < n; i++) {
            if (k > static_cast<int>(sizeof(out)) - 4) { if (!write_all(_M_fd, out, static_cast<size_t>(k))) return false; k = 0; }
            const int m = put8(s[i], out + k);
            if (m < 0) { write_all(_M_fd, out, static_cast<size_t>(k)); return false; }
            k += m;
        }
        return write_all(_M_fd, out, static_cast<size_t>(k));
    }
}
/* reads up to n characters; 0: the end; -1: an error */
template<class C, class T> streamsize basic_filebuf<C, T>::_M_read(C *s, streamsize n)
{
    if constexpr (sizeof(C) == 1) return read_some(_M_fd, s, static_cast<size_t>(n));
    else {
        if (!_M_cv) _M_cv = new __file_conv;
        __file_conv &v = *_M_cv;
        streamsize k = 0;
        while (k < n) {
            int m = v.at < v.n ? get8(v.b + v.at, v.n - v.at, s[k]) : 0;
            if (m > 0) { v.at += m; k++; continue; }
            if (m < 0) { if (k) break; __throw_ios_failure("basic_filebuf::underflow: no UTF-8"); }
            if (k) break;                                   /* give what there is */
            memmove(v.b, v.b + v.at, static_cast<size_t>(v.n - v.at));
            v.n -= v.at;
            v.at = 0;
            const ssize_t r = read_some(_M_fd, v.b + v.n, sizeof(v.b) - static_cast<size_t>(v.n));
            if (r < 0) return -1;
            if (r == 0) { if (v.n) __throw_ios_failure("basic_filebuf::underflow: the last character is not complete"); return 0; }
            v.n += static_cast<int>(r);
        }
        return k;
    }
}
/* the put area goes to the file */
template<class C, class T> bool basic_filebuf<C, T>::_M_empty_out()
{
    if (!_M_writing) return true;
    const streamsize n = this->pptr() - this->pbase();
    if (n > 0) {
        const bool good = _M_write(this->pbase(), n);
        this->setp(this->pbase(), this->epptr());
        return good;
    }
    return true;
}
/* the file goes back to where the program is */
template<class C, class T> bool basic_filebuf<C, T>::_M_stop_reading()
{
    if (_M_writing || !this->gptr()) return true;
    long back = this->egptr() - this->gptr();
    if constexpr (sizeof(C) > 1) {
        char t[4];
        back = _M_cv ? _M_cv->n - _M_cv->at : 0;
        for (const C *p = this->gptr(); p != this->egptr(); ++p) back += put8(*p, t);
        if (_M_cv) _M_cv->n = _M_cv->at = 0;
    }
    this->setg(nullptr, nullptr, nullptr);
    return !back || ::lseek(_M_fd, -back, SEEK_CUR) >= 0;
}
template<class C, class T> typename T::int_type basic_filebuf<C, T>::underflow()
{
    if (_M_fd < 0 || !(_M_mode & ios_base::in)) return T::eof();
    if (_M_writing) { if (!_M_empty_out()) return T::eof(); _M_writing = false; this->setp(nullptr, nullptr); }
    if (this->gptr() < this->egptr()) return T::to_int_type(*this->gptr());
    _M_room();
    const bool keep = this->gptr() && this->gptr() > this->eback();
    if (keep) _M_buf[0] = this->gptr()[-1];
    const streamsize n = _M_read(_M_buf + 1, _M_size);
    if (n < 0) __throw_ios_failure("basic_filebuf::underflow: the file cannot be read");
    this->setg(_M_buf + !keep, _M_buf + 1, _M_buf + 1 + n);
    return n ? T::to_int_type(*this->gptr()) : T::eof();
}
template<class C, class T> typename T::int_type basic_filebuf<C, T>::pbackfail(int_type c)
{
    if (_M_fd < 0 || !(_M_mode & ios_base::in)) return T::eof();
    if (!this->gptr() || this->gptr() == this->eback()) {
        /* one step back in the file */
        if constexpr (sizeof(C) == 1) {
            if (seekoff(-1, ios_base::cur) == pos_type(off_type(-1))) return T::eof();
            if (T::eq_int_type(underflow(), T::eof())) return T::eof();
        } else return T::eof();
    } else this->gbump(-1);
    if (T::eq_int_type(c, T::eof())) return T::not_eof(c);
    if (!T::eq(T::to_char_type(c), *this->gptr())) *this->gptr() = T::to_char_type(c);      /* only here, not in the file */
    return c;
}
template<class C, class T> typename T::int_type basic_filebuf<C, T>::overflow(int_type c)
{
    if (_M_fd < 0 || !(_M_mode & ios_base::out)) return T::eof();
    if (!_M_writing) {
        if (!_M_stop_reading()) return T::eof();
        _M_room();
        _M_writing = true;
        this->setp(_M_buf, _M_buf + (_M_size > 1 ? _M_size : 0));
    } else if (!_M_empty_out()) return T::eof();
    if (T::eq_int_type(c, T::eof())) return T::not_eof(c);
    const C ch = T::to_char_type(c);
    if (this->pptr() < this->epptr()) { *this->pptr() = ch; this->pbump(1); return c; }
    return _M_write(&ch, 1) ? c : T::eof();
}
template<class C, class T> streamsize basic_filebuf<C, T>::xsputn(const C *s, streamsize n)
{
    if (n > this->epptr() - this->pptr() && n >= _M_size) {            /* more than the buffer holds: straight to the file */
        if (T::eq_int_type(overflow(), T::eof())) return 0;
        return _M_write(s, n) ? n : 0;
    }
    return basic_streambuf<C, T>::xsputn(s, n);
}
template<class C, class T> streamsize basic_filebuf<C, T>::xsgetn(C *s, streamsize n)
{
    if constexpr (sizeof(C) == 1) if (_M_fd >= 0 && (_M_mode & ios_base::in) && !_M_writing && n > _M_size + (this->egptr() - this->gptr())) {
        streamsize k = this->egptr() - this->gptr();
        if (k) { T::copy(s, this->gptr(), static_cast<size_t>(k)); this->__gbump(k); }
        while (k < n) {
            const ssize_t r = read_some(_M_fd, s + k, static_cast<size_t>(n - k));
            if (r < 0) __throw_ios_failure("basic_filebuf::xsgetn: the file cannot be read");
            if (r == 0) break;
            k += r;
        }
        _M_room();
        if (k) { _M_buf[0] = s[k - 1]; this->setg(_M_buf, _M_buf + 1, _M_buf + 1); }
        return k;
    }
    return basic_streambuf<C, T>::xsgetn(s, n);
}
template<class C, class T> streamsize basic_filebuf<C, T>::showmanyc()
{
    if (_M_fd < 0 || !(_M_mode & ios_base::in)) return -1;
    struct stat st;
    if (sizeof(C) > 1 || fstat(_M_fd, &st) < 0 || !S_ISREG(st.st_mode)) return 0;
    const off_t at = ::lseek(_M_fd, 0, SEEK_CUR);
    return at >= 0 && at < st.st_size ? st.st_size - at : 0;
}
template<class C, class T> basic_streambuf<C, T> *basic_filebuf<C, T>::setbuf(C *b, streamsize n)
{
    if (_M_buf || n < 0) return this;                       /* too late: reading or writing has begun */
    if (b && n > 2) { _M_buf = b; _M_size = n - 1; }
    else if (!n) _M_size = 1;
    else if (!b) _M_size = n;
    return this;
}
template<class C, class T> int basic_filebuf<C, T>::sync() { return _M_empty_out() ? 0 : -1; }
template<class C, class T> typename T::pos_type basic_filebuf<C, T>::seekoff(off_type off, ios_base::seekdir d, ios_base::openmode)
{
    const pos_type bad(off_type(-1));
    if (_M_fd < 0 || (sizeof(C) > 1 && off)) return bad;
    if (d == ios_base::cur && !off) {                       /* only a question */
        const off_t at = ::lseek(_M_fd, 0, SEEK_CUR);
        if (at < 0) return bad;
        char t[4];
        long delta = 0;
        if (_M_writing) { if constexpr (sizeof(C) == 1) delta = this->pptr() - this->pbase(); else for (const C *p = this->pbase(); p != this->pptr(); ++p) delta += put8(*p, t); }
        else if (this->gptr()) {
            if constexpr (sizeof(C) == 1) delta = -(this->egptr() - this->gptr());
            else { if (_M_cv) delta = _M_cv->at - _M_cv->n; for (const C *p = this->gptr(); p != this->egptr(); ++p) delta -= put8(*p, t); }
        }
        return pos_type(at + delta);
    }
    if (_M_writing) { if (!_M_empty_out()) return bad; _M_writing = false; this->setp(nullptr, nullptr); }
    else if (!_M_stop_reading()) return bad;
    const off_t at = ::lseek(_M_fd, off, d == ios_base::beg ? SEEK_SET : d == ios_base::cur ? SEEK_CUR : SEEK_END);
    return at < 0 ? bad : pos_type(at);
}
template<class C, class T> typename T::pos_type basic_filebuf<C, T>::seekpos(pos_type p, ios_base::openmode)
{
    const pos_type bad(off_type(-1));
    if (_M_fd < 0) return bad;
    if (_M_writing) { if (!_M_empty_out()) return bad; _M_writing = false; this->setp(nullptr, nullptr); }
    else { this->setg(nullptr, nullptr, nullptr); if (_M_cv) _M_cv->n = _M_cv->at = 0; }
    return ::lseek(_M_fd, off_type(p), SEEK_SET) < 0 ? bad : p;
}

template class basic_filebuf<char>;
template class basic_filebuf<wchar_t>;

}
