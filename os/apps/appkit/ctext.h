/* ctext.h -- what stands where in a source text, without a compiler: its definitions, the function around a line,
 * whole words.  Used by the kit (src_find.c) and by DeviBuilder's tools (apps/builder/bld_src.c).  C, .asm and .mk files. */
#ifndef CTEXT_H
#define CTEXT_H
#include <stddef.h>
/* kind: f a function, p only its declaration, t a type, v a variable, d a #define */
struct cdef { int line, end; char kind; const char *name; int nlen; const char *sig; int slen; };      /* sig: its first line, up to the { */
int  c_defs(const char *file, const char *t, size_t n, int (*fn)(void *arg, const struct cdef *d), void *arg);     /* fn: 1 stops */
int  c_word(const char *at, const char *begin, const char *word, size_t wl);       /* 1: a whole word stands here */
int  c_line(const char *t, const char *at);                 /* the line of a place, from 1 */
const char *c_goto(const char *t, size_t n, int line);      /* where that line begins, 0: there are not so many */
#endif
