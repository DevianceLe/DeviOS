/* stdint.h -- minimal fixed-width integer types + limits for the DeviOS
 * C compiler.
 *
 * The compiler is freestanding (no libc), so it ships its own stdint.h.  Test
 * programs compiled by the compiler #include <stdint.h>, and the compiler's
 * preprocessor inlines THIS file (resolved from the compiler's built-in include
 * path).  The typedefs mirror gcc's base types exactly, so that should a host
 * build ever pull in both this and gcc's stdint.h, the duplicate typedefs are
 * identical and legal.
 *
 * Target-aware: the compiler predefines __x86_64__ (and __LP64__) for its
 * x86-64 target and __i386__ for i386; gcc predefines __x86_64__ for the
 * native 64-bit host build too, so that build gets the LP64 uintptr_t.
 *
 *   x86-64 (LP64): int64_t / uint64_t / intptr_t / uintptr_t are long,
 *                  size_t is unsigned long.
 *   i386:          int/uint/pointer are all 32 bits; there is no long long. */
#ifndef STDINT_H
#define STDINT_H

#ifdef __x86_64__

typedef signed char        int8_t;
typedef unsigned char      uint8_t;
typedef signed short       int16_t;
typedef unsigned short     uint16_t;
typedef signed int         int32_t;
typedef unsigned int       uint32_t;
typedef signed long        int64_t;
typedef unsigned long      uint64_t;
typedef unsigned long      uintptr_t;   /* 64-bit address */
typedef signed long        intptr_t;
typedef unsigned long      size_t;

#define INT8_MIN   (-127 - 1)
#define INT8_MAX   127
#define UINT8_MAX  255u

#define INT16_MIN  (-32767 - 1)
#define INT16_MAX  32767
#define UINT16_MAX 65535u

#define INT32_MIN  (-2147483647 - 1)
#define INT32_MAX  2147483647
#define UINT32_MAX 4294967295u

#define INT64_MIN  (-9223372036854775807L - 1)
#define INT64_MAX  9223372036854775807L
#define UINT64_MAX 18446744073709551615UL

#define SIZE_MAX   UINT64_MAX
#define PTRDIFF_MAX INT64_MAX
#define NULL       ((void *)0)

#else

typedef signed char        int8_t;
typedef unsigned char      uint8_t;
typedef signed short       int16_t;
typedef unsigned short     uint16_t;
typedef signed int         int32_t;
typedef unsigned int       uint32_t;
typedef unsigned int       uintptr_t;   /* 32-bit address fits in unsigned int */
typedef signed int         intptr_t;

#define INT8_MIN   (-127 - 1)
#define INT8_MAX   127
#define UINT8_MAX  255u

#define INT16_MIN  (-32767 - 1)
#define INT16_MAX  32767
#define UINT16_MAX 65535u

#define INT32_MIN  (-2147483647 - 1)
#define INT32_MAX  2147483647
#define UINT32_MAX 4294967295u

#define SIZE_MAX   UINT32_MAX
#define PTRDIFF_MAX INT32_MAX
#define NULL       ((void *)0)

#endif

#endif /* STDINT_H */
