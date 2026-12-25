/* util.c -- the small helpers every part of the compiler uses (util.h). */
#include "cc.h"
#include "util.h"

int p_prefix(const char *s, const char *pre)
{
    while (*pre) { if (*s != *pre) return 0; s++; pre++; }
    return 1;
}
char *p_dupn(const char *s, uint32_t n)
{
    char *d = (char *)heap_alloc(n + 1);
    for (uint32_t i = 0; i < n; i++) d[i] = s[i];
    d[n] = 0;
    return d;
}
void *zalloc(uint32_t n)
{
    char *p = (char *)heap_alloc(n);
    for (uint32_t i = 0; i < n; i++) p[i] = 0;
    return p;
}
void *cc_grow(void *v, int n, int *cap, uint32_t sz)
{
    if (n < *cap) return v;
    int nc = *cap ? *cap * 2 : 8;
    char *q = (char *)zalloc((uint32_t)nc * sz);
    for (uint32_t i = 0; i < (uint32_t)n * sz; i++) q[i] = ((char *)v)[i];
    *cap = nc;
    return q;
}
uint32_t align_up(uint32_t v, uint32_t a) { return a > 1 ? (v + a - 1) / a * a : v; }

unsigned long long cc64_udiv(unsigned long long a, unsigned long long b, unsigned long long *rem)
{
    unsigned long long q = 0, r = 0;
    for (int i = 63; i >= 0; i--) {
        r = (r << 1) | ((a >> i) & 1);
        if (r >= b) { r -= b; q |= 1ULL << i; }
    }
    if (rem) *rem = r;
    return q;
}

void cc64_mul(unsigned long long a, unsigned long long b, unsigned long long *lo, unsigned long long *hi)
{
    unsigned long long al = a & 0xFFFFFFFFULL, ah = a >> 32, bl = b & 0xFFFFFFFFULL, bh = b >> 32;
    unsigned long long ll = al * bl, lh = al * bh, hl = ah * bl, hh = ah * bh;
    unsigned long long mid = (ll >> 32) + (lh & 0xFFFFFFFFULL) + (hl & 0xFFFFFFFFULL);
    *lo = (ll & 0xFFFFFFFFULL) | (mid << 32);
    *hi = hh + (lh >> 32) + (hl >> 32) + (mid >> 32);
}
