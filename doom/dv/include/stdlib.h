#ifndef DV_STDLIB_H
#define DV_STDLIB_H
#include <stddef.h>
void *malloc(size_t n);
void *calloc(size_t n, size_t size);
void *realloc(void *p, size_t n);
void  free(void *p);
void  exit(int code) __attribute__((noreturn));
char *getenv(const char *name);
int   atoi(const char *s);
int   abs(int v);
long  strtol(const char *s, char **end, int base);
unsigned long strtoul(const char *s, char **end, int base);
#endif
