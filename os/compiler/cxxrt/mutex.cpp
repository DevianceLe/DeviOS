/* mutex.cpp -- what <mutex>, <shared_mutex> and <condition_variable> need besides the C library's functions */
#include "rt.h"
#include <condition_variable>
#include <shared_mutex>
#include <sched.h>

namespace std {

static const long second = 1000000000, forever = numeric_limits<long>::max();
static long now() noexcept { return chrono::steady_clock::now().time_since_epoch().count(); }
static struct timespec at(clockid_t c, long in) noexcept
{
    struct timespec t = {};
    clock_gettime(c, &t);
    const long n = t.tv_nsec + in % second;
    t.tv_sec += in / second + n / second;
    t.tv_nsec = n % second;
    return t;
}
/* The timed locks of the C library go by the time of day, which somebody may set: so not more than a second at once. */
template<class F> static bool timed(long ns, F f)
{
    const long start = now();
    for (;;) {
        const long left = ns == forever ? second : ns - (now() - start);
        if (left <= 0) return false;
        const struct timespec t = at(CLOCK_REALTIME, left < second ? left : second);
        const int e = f(&t);
        if (e == 0) return true;
        if (e != ETIMEDOUT) return false;
    }
}
bool __mutex_timed(pthread_mutex_t *m, long ns) { return pthread_mutex_trylock(m) == 0 || (ns > 0 && timed(ns, [m](const struct timespec *t) { return pthread_mutex_timedlock(m, t); })); }
bool __rwlock_timed(pthread_rwlock_t *m, bool write, long ns)
{
    if ((write ? pthread_rwlock_trywrlock(m) : pthread_rwlock_tryrdlock(m)) == 0) return true;
    return ns > 0 && timed(ns, [m, write](const struct timespec *t) { return write ? pthread_rwlock_timedwrlock(m, t) : pthread_rwlock_timedrdlock(m, t); });
}
void __mutex_recursive(pthread_mutex_t *m)
{
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(m, &a);
    pthread_mutexattr_destroy(&a);
}

condition_variable::condition_variable()
{
    pthread_condattr_t a;
    pthread_condattr_init(&a);
    pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
    pthread_cond_init(&_M_c, &a);
    pthread_condattr_destroy(&a);
}
bool condition_variable::__wait_ns(pthread_mutex_t *m, long ns) noexcept
{
    if (ns > forever - second * 1000000000) { pthread_cond_wait(&_M_c, m); return true; }
    const struct timespec t = at(CLOCK_MONOTONIC, ns);
    return pthread_cond_timedwait(&_M_c, m, &t) != ETIMEDOUT;
}
namespace { struct Notice { condition_variable *c; mutex *m; }; }
static void at_exit(void *p) noexcept
{
    Notice *n = static_cast<Notice *>(p);
    n->m->unlock();
    n->c->notify_all();
    delete n;
}
void notify_all_at_thread_exit(condition_variable &c, unique_lock<mutex> l)
{
    Notice *n = new Notice{&c, l.mutex()};
    if (!__at_thread_exit(at_exit, n)) { delete n; __throw_bad_alloc(); }
    l.release();
}

/* Several locks at once: wait for one, only try the others; if one is not to be had give all back and wait for that one. */
void __lock_all(const __any_lock *l, int n)
{
    for (int first = 0;;) {
        l[first].__lock(l[first].__m);
        int k = 1;                                          /* so many are locked, from first on */
        struct Back { const __any_lock *l; int n, first, &k; ~Back() { if (k < n) while (k-- > 0) { const __any_lock &x = l[(first + k) % n]; x.__unlock(x.__m); } } };
        int next;
        {
            Back b{l, n, first, k};
            while (k < n && l[(first + k) % n].__try(l[(first + k) % n].__m)) k++;
            if (k == n) return;
            next = (first + k) % n;
        }
        first = next;
        sched_yield();
    }
}
int __try_lock_all(const __any_lock *l, int n)
{
    int k = 0;
    struct Back { const __any_lock *l; int n, &k; ~Back() { if (k < n) while (k-- > 0) l[k].__unlock(l[k].__m); } } b{l, n, k};
    for (; k < n; k++) if (!l[k].__try(l[k].__m)) { const int bad = k; return bad; }
    return -1;
}

/* call_once: one mutex for the whole program; the calls themselves run without it */
static pthread_mutex_t once_m = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t once_c = PTHREAD_COND_INITIALIZER;
bool __once_begin(int *s)
{
    pthread_mutex_lock(&once_m);
    while (*s == 1) pthread_cond_wait(&once_c, &once_m);
    const bool mine = *s == 0;
    if (mine) __atomic_store_n(s, 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&once_m);
    return mine;
}
void __once_end(int *s, bool ok) noexcept
{
    pthread_mutex_lock(&once_m);
    __atomic_store_n(s, ok ? 2 : 0, __ATOMIC_RELEASE);
    pthread_cond_broadcast(&once_c);
    pthread_mutex_unlock(&once_m);
}

}
