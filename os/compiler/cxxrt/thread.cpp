/* thread.cpp -- std::thread on the C library's threads */
#include <cxx/thread.h>
#include <system_error>
#include <sched.h>
#include <unistd.h>

namespace std {

thread::__work::~__work() {}

/* An exception that leaves the function finds no handler: the program ends (std::terminate). */
static void *start(void *p)
{
    struct Own { thread::__work *w; ~Own() { delete w; } } o{static_cast<thread::__work *>(p)};
    o.w->__run();
    return nullptr;
}
void thread::__start(__work *w)
{
    /* DeviOS's C library gives a thread 128 KB; C++ programs count on the 8 MB they have elsewhere */
    const size_t want = 8ul << 20;
    pthread_t t;
    pthread_attr_t a;
    size_t n = want;
    pthread_attr_init(&a);
    pthread_attr_getstacksize(&a, &n);
    if (n < want) pthread_attr_setstacksize(&a, want);
    int e = pthread_create(&t, &a, start, w);
    pthread_attr_destroy(&a);
    if (e && n < want) e = pthread_create(&t, nullptr, start, w);
    if (e) { delete w; __throw_system_error(e); }
    _M_i._M_t = t;
}
void thread::join()
{
    const int e = !joinable() ? EINVAL : pthread_equal(_M_i._M_t, pthread_self()) ? EDEADLK : pthread_join(_M_i._M_t, nullptr);
    if (e) __throw_system_error(e);
    _M_i = id();
}
void thread::detach()
{
    const int e = joinable() ? pthread_detach(_M_i._M_t) : EINVAL;
    if (e) __throw_system_error(e);
    _M_i = id();
}
unsigned thread::hardware_concurrency() noexcept { const long n = sysconf(_SC_NPROCESSORS_ONLN); return n > 0 ? static_cast<unsigned>(n) : 0; }

void __sleep_for(long ns) noexcept
{
    struct timespec t = {ns / 1000000000, ns % 1000000000};
    while (nanosleep(&t, &t) != 0 && errno == EINTR) {}
}
void this_thread::yield() noexcept { sched_yield(); }

}
