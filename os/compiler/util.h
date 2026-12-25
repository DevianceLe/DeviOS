/* util.h -- the small helpers every part of the compiler uses (util.c): strings that may hold NULs
 * go by length, memory comes from heap_alloc() and is never given back.  No libc. */
#ifndef UTIL_H
#define UTIL_H

#include "stdint.h"

static inline uint32_t p_slen(const char *s) { uint32_t n = 0; while (s[n]) n++; return n; }
/* n bytes of a and b are the same */
static inline int p_eqn(const char *a, const char *b, uint32_t n)
{ for (uint32_t i = 0; i < n; i++) if (a[i] != b[i]) return 0; return 1; }
/* 0 when one of them is no string */
static inline int p_streq(const char *a, const char *b)
{
    if (!a || !b) return 0;
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}
static inline int fits8(long long v) { return v >= -128 && v <= 127; }
static inline int fits32(long long v) { return v >= -2147483647LL - 1 && v <= 2147483647LL; }

int   p_prefix(const char *s, const char *pre);         /* s begins with pre */
char *p_dupn(const char *s, uint32_t n);                /* a copy of n bytes with a NUL behind them */
void *zalloc(uint32_t n);                               /* zeroed */
void *cc_grow(void *v, int n, int *cap, uint32_t sz);   /* room for one more behind the n elements of v: v or a bigger copy */
uint32_t align_up(uint32_t v, uint32_t a);

/* 64-bit division and the 128-bit product of two 64-bit values, without libgcc */
unsigned long long cc64_udiv(unsigned long long a, unsigned long long b, unsigned long long *rem);
void  cc64_mul(unsigned long long a, unsigned long long b, unsigned long long *lo, unsigned long long *hi);

#endif /* UTIL_H */
