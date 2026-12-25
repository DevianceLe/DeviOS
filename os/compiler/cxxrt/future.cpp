/* future.cpp -- the part of promises and futures that does not depend on the value's type */
#include "rt.h"
#include <future>

namespace std {

future_error::~future_error() noexcept {}
namespace {
struct Futures : error_category {
    const char *name() const noexcept override { return "future"; }
    string message(int v) const override
    {
        switch (static_cast<future_errc>(v)) {
        case future_errc::future_already_retrieved: return "the future was taken before";
        case future_errc::promise_already_satisfied: return "there is a value already";
        case future_errc::no_state: return "it belongs to no promise";
        case future_errc::broken_promise: return "the promise ended without a value";
        }
        return "unknown error";
    }
};
template<class T> struct Forever { union { T v; }; Forever() : v() {} ~Forever() {} };
}
const error_category &future_category() noexcept { static Forever<Futures> c; return c.v; }
void __throw_future_error(int e) { throw future_error(static_cast<future_errc>(e)); }

__future_state::__future_state() {}
__future_state::~__future_state() {}
void __future_state::__call_lazy() {}
void __future_state::__finish() {}
void __future_state::__use() { if (__atomic_exchange_n(&_M_used, true, __ATOMIC_ACQ_REL)) throw future_error(future_errc::future_already_retrieved); }
void __future_state::__claim()
{
    unique_lock<mutex> l(_M_m);
    while (_M_phase == 1) _M_c.wait(l);
    if (_M_phase) throw future_error(future_errc::promise_already_satisfied);
    _M_phase = 1;
}
void __future_state::__unclaim() noexcept { lock_guard<mutex> l(_M_m); _M_phase = 0; _M_c.notify_all(); }
/* The news is told while the lock is held: the moment it is free, another thread may see the value and end the state. */
void __future_state::__done(bool later) noexcept
{
    if (later) {
        __hold();
        { lock_guard<mutex> l(_M_m); _M_phase = 3; _M_c.notify_all(); }
        if (!__at_thread_exit(_S_ended, this)) _S_ended(this);
        return;
    }
    lock_guard<mutex> l(_M_m);
    _M_phase = 2;
    _M_c.notify_all();
}
void __future_state::_S_ended(void *p) noexcept
{
    __future_state *s = static_cast<__future_state *>(p);
    { lock_guard<mutex> l(s->_M_m); s->_M_phase = 2; s->_M_c.notify_all(); }
    s->__drop();
}
void __future_state::__wait()
{
    {
        unique_lock<mutex> l(_M_m);
        if (_M_lazy) { _M_lazy = false; l.unlock(); __call_lazy(); return; }
        while (_M_phase != 2) _M_c.wait(l);
    }
    __finish();
}
future_status __future_state::__wait_ns(long ns)
{
    {
        unique_lock<mutex> l(_M_m);
        if (_M_lazy) return future_status::deferred;
        if (_M_phase != 2 && (ns <= 0 || !_M_c.wait_for(l, chrono::nanoseconds(ns), [this] { return _M_phase == 2; }))) return future_status::timeout;
    }
    __finish();
    return future_status::ready;
}
void __future_state::__abandon() noexcept
{
    if (__atomic_load_n(&_M_refs, __ATOMIC_ACQUIRE) == 1) return;          /* nobody waits for it */
    lock_guard<mutex> l(_M_m);
    if (_M_phase) return;
    _M_e = make_exception_ptr(future_error(future_errc::broken_promise));
    _M_phase = 2;
    _M_c.notify_all();
}

}
