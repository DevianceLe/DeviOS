/* iostream.cpp -- cin, cout, cerr, clog and their wide brothers.
 *
 * They go through the C library's stdin, stdout and stderr, so that printf and cout can take turns.  After
 * sync_with_stdio(false) they have buffers of their own.  The streams are raw memory with the names of the streams:
 * they are made by the first ios_base::Init and never ended. */
#include <istream>
#include <errno.h>
#include <new>
#include <stdio.h>
#include <unistd.h>
#include <wchar.h>

namespace std {

namespace {
bool synced = true;

template<class C> class StdBuf : public basic_streambuf<C> {
    using T = char_traits<C>;
    using Int = typename T::int_type;
    FILE *f;
    C *own;                             /* the buffer of its own */
    Int last, ahead;                    /* wchar_t: the character looked at; char: the one read last */
    static constexpr int size = 4096;

    Int read1()
    {
        if constexpr (sizeof(C) == 1) { const int c = getc(f); return c == EOF ? T::eof() : T::to_int_type(static_cast<char>(c)); }
        else {
            mbstate_t st = {};
            wchar_t w = 0;
            for (;;) {
                const int c = getc(f);
                if (c == EOF) return T::eof();
                const char b = static_cast<char>(c);
                const size_t r = mbrtowc(&w, &b, 1, &st);
                if (r == size_t(-1)) return T::eof();
                if (r != size_t(-2)) return T::to_int_type(w);
            }
        }
    }
    bool write_out(const C *s, size_t n)
    {
        if constexpr (sizeof(C) == 1) return fwrite(s, 1, n, f) == n;
        else {
            for (size_t i = 0; i < n; i++) {
                mbstate_t st = {};
                char b[MB_LEN_MAX_];
                const size_t k = wcrtomb(b, s[i], &st);
                if (k == size_t(-1) || fwrite(b, 1, k, f) != k) return false;
            }
            return true;
        }
    }
    static constexpr size_t MB_LEN_MAX_ = 16;
    bool empty_out()
    {
        const size_t n = static_cast<size_t>(this->pptr() - this->pbase());
        if (!n) return true;
        this->setp(own, own + size);
        return write_out(own, n);
    }
public:
    explicit StdBuf(FILE *g) : f(g), own(nullptr), last(T::eof()), ahead(T::eof()) {}
    void unsync(bool output)
    {
        if (own) return;
        own = new C[size + 1];
        if (output) { fflush(f); this->setp(own, own + size); }
    }
protected:
    Int underflow() override
    {
        if (own) {
            if (this->gptr() < this->egptr()) return T::to_int_type(*this->gptr());
            const bool keep = this->gptr() && this->gptr() > this->eback();
            if (keep) own[0] = this->gptr()[-1];
            streamsize n = 0;
            if constexpr (sizeof(C) == 1) {
                do n = ::read(fileno(f), own + 1, size); while (n < 0 && errno == EINTR);
                if (n < 0) n = 0;
            } else {
                const Int c = read1();
                if (!T::eq_int_type(c, T::eof())) { own[1] = T::to_char_type(c); n = 1; }
            }
            this->setg(own + !keep, own + 1, own + 1 + n);
            return n ? T::to_int_type(own[1]) : T::eof();
        }
        if constexpr (sizeof(C) == 1) { const int c = getc(f); if (c == EOF) return T::eof(); ungetc(c, f); return T::to_int_type(static_cast<char>(c)); }
        else { if (T::eq_int_type(ahead, T::eof())) ahead = read1(); return ahead; }
    }
    Int uflow() override
    {
        if (own) return basic_streambuf<C>::uflow();
        if (T::eq_int_type(ahead, T::eof())) last = read1(); else { last = ahead; ahead = T::eof(); }
        return last;
    }
    Int pbackfail(Int c) override
    {
        if (own) {
            if (!this->gptr() || this->gptr() == this->eback()) return T::eof();
            this->gbump(-1);
            if (!T::eq_int_type(c, T::eof())) *this->gptr() = T::to_char_type(c);
            return T::not_eof(c);
        }
        if (T::eq_int_type(c, T::eof())) { c = last; if (T::eq_int_type(c, T::eof())) return c; }
        last = T::eof();
        if constexpr (sizeof(C) == 1) return ungetc(static_cast<unsigned char>(T::to_char_type(c)), f) == EOF ? T::eof() : c;
        else { if (!T::eq_int_type(ahead, T::eof())) return T::eof(); return ahead = c; }
    }
    streamsize xsgetn(C *s, streamsize n) override
    {
        if (own || sizeof(C) > 1) return basic_streambuf<C>::xsgetn(s, n);
        const size_t k = fread(s, 1, static_cast<size_t>(n), f);
        last = k ? T::to_int_type(s[k - 1]) : T::eof();
        return static_cast<streamsize>(k);
    }
    Int overflow(Int c) override
    {
        if (own && !empty_out()) return T::eof();
        if (T::eq_int_type(c, T::eof())) return own || !fflush(f) ? T::not_eof(c) : T::eof();
        const C ch = T::to_char_type(c);
        if (own) return this->sputc(ch);
        return write_out(&ch, 1) ? c : T::eof();
    }
    streamsize xsputn(const C *s, streamsize n) override
    {
        if (own && n < size) return basic_streambuf<C>::xsputn(s, n);
        if (own && !empty_out()) return 0;
        return write_out(s, static_cast<size_t>(n)) ? n : 0;
    }
    int sync() override { return (!own || empty_out()) && !fflush(f) ? 0 : -1; }
    typename T::pos_type seekoff(streamoff o, ios_base::seekdir d, ios_base::openmode) override
    {
        if (own || sizeof(C) > 1) return typename T::pos_type(streamoff(-1));
        if (fseeko(f, o, d == ios_base::beg ? SEEK_SET : d == ios_base::cur ? SEEK_CUR : SEEK_END)) return typename T::pos_type(streamoff(-1));
        return typename T::pos_type(ftello(f));
    }
    typename T::pos_type seekpos(typename T::pos_type p, ios_base::openmode m) override { return seekoff(streamoff(p), ios_base::beg, m); }
};

template<class B> struct Room { alignas(B) char c[sizeof(B)]; B *at() { return reinterpret_cast<B *>(c); } };
Room<StdBuf<char>> in_b, out_b, err_b;
Room<StdBuf<wchar_t>> win_b, wout_b, werr_b;
int users;
}

alignas(istream) char in_room[sizeof(istream)] __asm__("_ZSt3cin");
alignas(ostream) char out_room[sizeof(ostream)] __asm__("_ZSt4cout");
alignas(ostream) char err_room[sizeof(ostream)] __asm__("_ZSt4cerr");
alignas(ostream) char log_room[sizeof(ostream)] __asm__("_ZSt4clog");
alignas(wistream) char win_room[sizeof(wistream)] __asm__("_ZSt4wcin");
alignas(wostream) char wout_room[sizeof(wostream)] __asm__("_ZSt5wcout");
alignas(wostream) char werr_room[sizeof(wostream)] __asm__("_ZSt5wcerr");
alignas(wostream) char wlog_room[sizeof(wostream)] __asm__("_ZSt5wclog");
extern istream cin;
extern ostream cout, cerr, clog;
extern wistream wcin;
extern wostream wcout, wcerr, wclog;

ios_base::Init::Init()
{
    if (__atomic_fetch_add(&users, 1, __ATOMIC_ACQ_REL)) return;
    ::new (static_cast<void *>(in_b.c)) StdBuf<char>(stdin);
    ::new (static_cast<void *>(out_b.c)) StdBuf<char>(stdout);
    ::new (static_cast<void *>(err_b.c)) StdBuf<char>(stderr);
    ::new (static_cast<void *>(win_b.c)) StdBuf<wchar_t>(stdin);
    ::new (static_cast<void *>(wout_b.c)) StdBuf<wchar_t>(stdout);
    ::new (static_cast<void *>(werr_b.c)) StdBuf<wchar_t>(stderr);
    ::new (static_cast<void *>(in_room)) istream(in_b.at());
    ::new (static_cast<void *>(out_room)) ostream(out_b.at());
    ::new (static_cast<void *>(err_room)) ostream(err_b.at());
    ::new (static_cast<void *>(log_room)) ostream(err_b.at());
    ::new (static_cast<void *>(win_room)) wistream(win_b.at());
    ::new (static_cast<void *>(wout_room)) wostream(wout_b.at());
    ::new (static_cast<void *>(werr_room)) wostream(werr_b.at());
    ::new (static_cast<void *>(wlog_room)) wostream(werr_b.at());
    cin.tie(&cout);
    cerr.setf(unitbuf);
    cerr.tie(&cout);
    wcin.tie(&wcout);
    wcerr.setf(unitbuf);
    wcerr.tie(&wcout);
    __atomic_add_fetch(&users, 1, __ATOMIC_ACQ_REL);        /* so that the count never comes back to 0 */
}
ios_base::Init::~Init()
{
    if (__atomic_sub_fetch(&users, 1, __ATOMIC_ACQ_REL) != 1) return;
    try {
        cout.flush();
        cerr.flush();
        clog.flush();
        wcout.flush();
        wcerr.flush();
        wclog.flush();
    } catch (...) {}
}
bool ios_base::sync_with_stdio(bool on)
{
    const bool was = synced;
    if (!on && synced) {
        Init i;
        in_b.at()->unsync(false);
        out_b.at()->unsync(true);
        win_b.at()->unsync(false);
        wout_b.at()->unsync(true);
        synced = false;
    }
    return was;
}

}
