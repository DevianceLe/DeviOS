/* hash.cpp -- the hash of strings and of floating point numbers: Austin Appleby's MurmurHash2 for
 * 64 bits (public domain); the seed gives the same order in unordered containers as other systems have */
#include <cxx/hash.h>
#include <string.h>

namespace std {

static unsigned long mix(unsigned long v) { return v ^ (v >> 47); }
size_t __hash_bytes(const void *data, size_t n) noexcept
{
    const unsigned long mul = 0xc6a4a7935bd1e995ul;
    const unsigned char *p = static_cast<const unsigned char *>(data);
    unsigned long h = 0xc70f6907ul ^ (n * mul);
    for (; n >= 8; n -= 8, p += 8) {
        unsigned long k;
        memcpy(&k, p, 8);
        h ^= mix(k * mul) * mul;
        h *= mul;
    }
    if (n) {
        unsigned long k = 0;
        while (n--) k = k << 8 | p[n];
        h ^= k;
        h *= mul;
    }
    h = mix(h) * mul;
    return mix(h);
}

}
