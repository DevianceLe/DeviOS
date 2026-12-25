/* wait.cpp -- locks for atomics of odd sizes, and waiting for a value to change (C++20) */
#include <atomic>
#include <errno.h>
#include <limits.h>
#include <sched.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

namespace std {

namespace {
enum { FUTEX_WAIT_PRIVATE = 128, FUTEX_WAKE_PRIVATE = 129 };
struct Place { unsigned char lock; unsigned seq, sleepers; char rest[52]; };        /* a cache line each */
Place places[64];
Place &place(const volatile void *p) { const unsigned long a = reinterpret_cast<unsigned long>(p); return places[(a >> 3 ^ a >> 12) % 64]; }
}
void __atomic_lock(const volatile void *p) noexcept
{
    Place &l = place(p);
    for (int n = 0; __atomic_exchange_n(&l.lock, 1, __ATOMIC_SEQ_CST); n++) if (n < 100) __asm__ __volatile__("pause"); else sched_yield();
}
void __atomic_unlock(const volatile void *p) noexcept { __atomic_store_n(&place(p).lock, 0, __ATOMIC_SEQ_CST); }

/* A sleeper says that it is there, reads the count and looks at its value once more.  Who changed a value counts one
 * up and wakes everybody at this place; all of them look again. */
unsigned __wait_begin(const volatile void *p) noexcept { Place &l = place(p); __atomic_fetch_add(&l.sleepers, 1, __ATOMIC_SEQ_CST); return __atomic_load_n(&l.seq, __ATOMIC_SEQ_CST); }
void __wait_sleep(const volatile void *p, unsigned seen) noexcept { syscall(SYS_futex, &place(p).seq, FUTEX_WAIT_PRIVATE, seen, nullptr, nullptr, 0); }
bool __wait_sleep_ns(const volatile void *p, unsigned seen, long ns) noexcept
{
    struct timespec t = {ns / 1000000000, ns % 1000000000};
    return syscall(SYS_futex, &place(p).seq, FUTEX_WAIT_PRIVATE, seen, &t, nullptr, 0) == 0 || errno != ETIMEDOUT;
}
void __wait_end(const volatile void *p) noexcept { __atomic_fetch_sub(&place(p).sleepers, 1, __ATOMIC_SEQ_CST); }
void __wait_wake(const volatile void *p) noexcept
{
    Place &l = place(p);
    __atomic_fetch_add(&l.seq, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&l.sleepers, __ATOMIC_SEQ_CST)) syscall(SYS_futex, &l.seq, FUTEX_WAKE_PRIVATE, INT_MAX, nullptr, nullptr, 0);
}

}
