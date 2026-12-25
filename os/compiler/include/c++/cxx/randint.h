/* cxx/randint.h -- a whole number in a range from a random bit generator (for <random>, shuffle and sample) */
#ifndef _CXX_RANDINT_H
#define _CXX_RANDINT_H

#include <type_traits>

namespace std {

/* 0 ... __max, every number equally often */
template<class _Gen> unsigned long __rand_upto(_Gen &__g, unsigned long __max)
{
    constexpr unsigned long __gmin = _Gen::min(), __gmax = static_cast<unsigned long>(_Gen::max()) - __gmin;
    if (__max == __gmax) return static_cast<unsigned long>(__g()) - __gmin;
    if (__max < __gmax) {
        const unsigned long __n = __max + 1;
        if constexpr (__gmax == 0xffffffffUL) {
            /* D. Lemire: Fast random integer generation in an interval (2019) */
            unsigned long __m = (static_cast<unsigned long>(__g()) - __gmin) * __n;
            if ((__m & 0xffffffffUL) < __n) {
                const unsigned long __t = (0x100000000UL - __n) % __n;
                while ((__m & 0xffffffffUL) < __t) __m = (static_cast<unsigned long>(__g()) - __gmin) * __n;
            }
            return __m >> 32;
        } else if constexpr (__gmax == ~0UL) {
            unsigned __int128 __m = static_cast<unsigned __int128>(static_cast<unsigned long>(__g()) - __gmin) * __n;
            if (static_cast<unsigned long>(__m) < __n) {
                const unsigned long __t = -__n % __n;
                while (static_cast<unsigned long>(__m) < __t) __m = static_cast<unsigned __int128>(static_cast<unsigned long>(__g()) - __gmin) * __n;
            }
            return static_cast<unsigned long>(__m >> 64);
        } else {
            /* the generator's numbers in equal parts; what is left over at the end does not count */
            const unsigned long __part = __gmax / __n, __end = __part * __n;
            unsigned long __v;
            do __v = static_cast<unsigned long>(__g()) - __gmin; while (__v >= __end);
            return __v / __part;
        }
    }
    /* more than the generator gives at once: one number for the upper part, one for the lower */
    if constexpr (__gmax != ~0UL) {
        constexpr unsigned long __n = __gmax + 1;
        for (;;) {
            const unsigned long __hi = __n * std::__rand_upto(__g, __max / __n);
            const unsigned long __v = __hi + (static_cast<unsigned long>(__g()) - __gmin);
            if (__v <= __max && __v >= __hi) return __v;
        }
    }
    __builtin_unreachable();
}

}

#endif
