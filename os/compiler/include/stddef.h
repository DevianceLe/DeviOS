/* stddef.h -- the DeviOS C compiler's freestanding <stddef.h> (x86-64,
 * LP64; the types are gcc's, so objects from both compilers agree). */
#ifndef _DEVIOS_STDDEF_H
#define _DEVIOS_STDDEF_H

typedef unsigned long size_t;
typedef long ptrdiff_t;
#ifndef __cplusplus
typedef int wchar_t;
#endif
typedef struct { long long __max_align_ll __attribute__((aligned(16))); } max_align_t;

#ifndef NULL
#ifdef __cplusplus
#define NULL nullptr
#else
#define NULL ((void *)0)
#endif
#endif
#define offsetof(type, member) __builtin_offsetof(type, member)

#endif
