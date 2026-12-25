/* cxx/thread.h -- class thread and this_thread (<thread>, <future>) */
#ifndef _CXX_THREAD_H
#define _CXX_THREAD_H

#include <chrono>
#include <iosfwd>
#include <pthread.h>
#include <tuple>
#include <cxx/hash.h>
#include <cxx/refwrap.h>

namespace std {

class thread {
public:
    typedef pthread_t native_handle_type;
    class id {
        friend class thread;
        friend struct hash<id>;
        pthread_t _M_t;
    public:
        id() noexcept : _M_t() {}
        explicit id(pthread_t __t) noexcept : _M_t(__t) {}
        friend bool operator==(id __a, id __b) noexcept { return __a._M_t == __b._M_t; }
#ifdef _CXX_SPACESHIP
        friend strong_ordering operator<=>(id __a, id __b) noexcept { return (unsigned long)__a._M_t <=> (unsigned long)__b._M_t; }
#else
        friend bool operator!=(id __a, id __b) noexcept { return __a._M_t != __b._M_t; }
        friend bool operator<(id __a, id __b) noexcept { return (unsigned long)__a._M_t < (unsigned long)__b._M_t; }
        friend bool operator>(id __a, id __b) noexcept { return __b < __a; }
        friend bool operator<=(id __a, id __b) noexcept { return !(__b < __a); }
        friend bool operator>=(id __a, id __b) noexcept { return !(__a < __b); }
#endif
        template<class _Ch, class _Tr> friend basic_ostream<_Ch, _Tr> &operator<<(basic_ostream<_Ch, _Tr> &__o, id __i) { if (__i._M_t == pthread_t()) return __o << "thread::id of a non-executing thread"; return __o << (unsigned long)__i._M_t; }
    };
    /* what a thread has to do */
    struct __work { virtual ~__work(); virtual void __run() = 0; };
private:
    id _M_i;
    template<class _Tp> struct _Job : __work {
        _Tp _M_a;                                           /* the function and its arguments */
        template<class... _Us> explicit _Job(_Us &&...__u) : _M_a(static_cast<_Us &&>(__u)...) {}
        template<size_t... _Ix> void _M_call(index_sequence<_Ix...>) { std::__invoke(std::get<_Ix>(static_cast<_Tp &&>(_M_a))...); }
        void __run() override { _M_call(make_index_sequence<tuple_size_v<_Tp>>()); }
    };
public:
    thread() noexcept {}
    template<class _Fn, class... _Args, enable_if_t<!is_same_v<remove_cv_t<remove_reference_t<_Fn>>, thread>, int> = 0> explicit thread(_Fn &&__f, _Args &&...__args)
    {
        static_assert(is_invocable_v<decay_t<_Fn>, decay_t<_Args>...>, "std::thread: the function cannot be called with (copies of) these arguments; a reference has to be passed with std::ref");
        __start(new _Job<tuple<decay_t<_Fn>, decay_t<_Args>...>>(static_cast<_Fn &&>(__f), static_cast<_Args &&>(__args)...));
    }
    void __start(__work *);                                 /* takes the object; this and the next three are in the runtime */
    void join();
    void detach();
    static unsigned hardware_concurrency() noexcept;
    ~thread() { if (joinable()) std::terminate(); }
    thread(const thread &) = delete;
    thread(thread &&__t) noexcept : _M_i(__t._M_i) { __t._M_i = id(); }
    thread &operator=(const thread &) = delete;
    thread &operator=(thread &&__t) noexcept { if (joinable()) std::terminate(); _M_i = __t._M_i; __t._M_i = id(); return *this; }
    void swap(thread &__t) noexcept { const id __i = _M_i; _M_i = __t._M_i; __t._M_i = __i; }
    bool joinable() const noexcept { return !(_M_i == id()); }
    id get_id() const noexcept { return _M_i; }
    native_handle_type native_handle() { return _M_i._M_t; }
};
inline void swap(thread &__a, thread &__b) noexcept { __a.swap(__b); }
template<> struct hash<thread::id> { size_t operator()(const thread::id &__i) const noexcept { return hash<unsigned long>()((unsigned long)__i._M_t); } };

void __sleep_for(long) noexcept;                            /* nanoseconds; in the runtime */
namespace this_thread {
inline thread::id get_id() noexcept { return thread::id(pthread_self()); }
void yield() noexcept;
template<class _Rp, class _Pd> void sleep_for(const chrono::duration<_Rp, _Pd> &__d)
{
    if (!(__d > __d.zero())) return;
    std::__sleep_for(chrono::duration<double>(__d).count() > 9e9 ? numeric_limits<long>::max() : chrono::ceil<chrono::nanoseconds>(__d).count());
}
template<class _Ck, class _Du> void sleep_until(const chrono::time_point<_Ck, _Du> &__t) { for (auto __n = _Ck::now(); __n < __t; __n = _Ck::now()) this_thread::sleep_for(__t - __n); }
}

}

#endif
