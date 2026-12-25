/* clock.cpp -- the clocks of <chrono> */
#include <chrono>

namespace std {
namespace chrono {

static nanoseconds read(clockid_t c) noexcept
{
    struct timespec t = {};
    clock_gettime(c, &t);
    return nanoseconds(t.tv_sec * 1000000000L + t.tv_nsec);
}
system_clock::time_point system_clock::now() noexcept { return time_point(read(CLOCK_REALTIME)); }
steady_clock::time_point steady_clock::now() noexcept { return time_point(read(CLOCK_MONOTONIC)); }

}
}
