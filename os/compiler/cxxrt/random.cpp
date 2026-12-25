/* random.cpp -- random numbers from the system, seeds, and multiplication with 128 bits in between */
#include <random>
#include <errno.h>
#include <sys/random.h>

namespace std {

unsigned random_device::operator()()
{
    unsigned v = 0;
    size_t n = 0;
    while (n < sizeof(v)) {
        const ssize_t k = getrandom(reinterpret_cast<char *>(&v) + n, sizeof(v) - n, 0);
        if (k > 0) n += static_cast<size_t>(k);
        else if (k == 0 || errno != EINTR) __throw_runtime_error("random_device: the system gives no random numbers");
    }
    return v;
}
unsigned long __rand_mulmod(unsigned long a, unsigned long x, unsigned long c, unsigned long m) noexcept
{
    /* a, x and c are smaller than m, so the quotient fits */
    unsigned long lo, hi, q, r;
    __asm__("mulq %3" : "=a"(lo), "=d"(hi) : "a"(a), "r"(x) : "cc");
    lo += c;
    hi += lo < c;
    __asm__("divq %4" : "=a"(q), "=d"(r) : "a"(lo), "d"(hi), "r"(m) : "cc");
    return r;
}
void seed_seq::__fill(uint_least32_t *b, size_t n) const
{
    if (!n) return;
    const size_t s = _M_v.size(), t = n >= 623 ? 11 : n >= 68 ? 7 : n >= 39 ? 5 : n >= 7 ? 3 : (n - 1) / 2, p = (n - t) / 2, q = p + t, m = s + 1 > n ? s + 1 : n;
    auto mix = [](uint_least32_t x) { return x ^ (x >> 27); };
    for (size_t k = 0; k < n; k++) b[k] = 0x8b8b8b8bu;
    for (size_t k = 0; k < m; k++) {
        const size_t i = k % n;
        const uint_least32_t r = 1664525u * mix(b[i] ^ b[(k + p) % n] ^ b[(k + n - 1) % n]);
        const uint_least32_t r2 = r + static_cast<uint_least32_t>(k == 0 ? s : k <= s ? i + _M_v[k - 1] : i);
        b[(k + p) % n] += r;
        b[(k + q) % n] += r2;
        b[i] = r2;
    }
    for (size_t k = m; k < m + n; k++) {
        const size_t i = k % n;
        const uint_least32_t r = 1566083941u * mix(b[i] + b[(k + p) % n] + b[(k + n - 1) % n]);
        const uint_least32_t r2 = r - static_cast<uint_least32_t>(i);
        b[(k + p) % n] ^= r;
        b[(k + q) % n] ^= r2;
        b[i] = r2;
    }
}

}
