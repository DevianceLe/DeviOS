/* cxxrt/memory.cpp -- the counters of shared_ptr */
#include <memory>

namespace std {

bad_weak_ptr::~bad_weak_ptr() noexcept {}
const char *bad_weak_ptr::what() const noexcept { return "bad_weak_ptr"; }
void __throw_bad_weak_ptr() { throw bad_weak_ptr(); }

__counters::~__counters() {}
void *__counters::__deleter(const type_info &) noexcept { return nullptr; }

bool __counters::__share_if_alive() noexcept
{
    long n = __atomic_load_n(&_M_use, __ATOMIC_RELAXED);
    while (n) if (__atomic_compare_exchange_n(&_M_use, &n, n + 1, true, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return true;
    return false;
}
void __counters::__leave() noexcept
{
    if (__atomic_fetch_sub(&_M_use, 1, __ATOMIC_ACQ_REL) != 1) return;
    __end_object();
    __unwatch();
}
void __counters::__unwatch() noexcept { if (__atomic_fetch_sub(&_M_weak, 1, __ATOMIC_ACQ_REL) == 1) __end_self(); }

/* shared_ptrs that several threads change: a few locks for all of them */
static char locks[16];
static char *lock_of(const void *p) { const size_t a = reinterpret_cast<size_t>(p); return &locks[(a >> 4 ^ a >> 9) % 16]; }
__sp_lock::__sp_lock(const void *p) noexcept : _M_p(p)
{
    while (__atomic_exchange_n(lock_of(p), 1, __ATOMIC_ACQUIRE)) while (__atomic_load_n(lock_of(p), __ATOMIC_RELAXED)) __asm__ volatile("pause");
}
__sp_lock::~__sp_lock() { __atomic_store_n(lock_of(_M_p), 0, __ATOMIC_RELEASE); }

}
