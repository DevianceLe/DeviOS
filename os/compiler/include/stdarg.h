/* stdarg.h -- the DeviOS C compiler's <stdarg.h>: the System V AMD64
 * va_list (the compiler's __builtin_va_list), so a va_list can be passed
 * between objects of either compiler. */
#ifndef _DEVIOS_STDARG_H
#define _DEVIOS_STDARG_H

typedef __builtin_va_list va_list;
typedef __builtin_va_list __gnuc_va_list;
#define va_start(ap, last) __builtin_va_start(ap, last)
#define va_arg(ap, type)   __builtin_va_arg(ap, type)
#define va_end(ap)         __builtin_va_end(ap)
#define va_copy(dst, src)  __builtin_va_copy(dst, src)
#define __va_copy(dst, src) __builtin_va_copy(dst, src)

#endif
