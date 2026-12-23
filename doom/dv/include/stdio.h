/* the C library calls Doom makes, on libdvsys (../libc.c) */
#ifndef DV_STDIO_H
#define DV_STDIO_H
#include <stddef.h>
#include <stdarg.h>
typedef struct dv_file FILE;
extern FILE *const dv_stdout, *const dv_stderr;
#define stdout dv_stdout
#define stderr dv_stderr
#define EOF (-1)
#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2
FILE  *fopen(const char *path, const char *mode);
int    fclose(FILE *f);
int    fflush(FILE *f);
size_t fread(void *p, size_t size, size_t n, FILE *f);
size_t fwrite(const void *p, size_t size, size_t n, FILE *f);
int    fseek(FILE *f, long off, int whence);
long   ftell(FILE *f);
char  *fgets(char *s, int n, FILE *f);
int    printf(const char *fmt, ...);
int    fprintf(FILE *f, const char *fmt, ...);
int    vfprintf(FILE *f, const char *fmt, va_list ap);
int    snprintf(char *b, size_t n, const char *fmt, ...);
int    vsnprintf(char *b, size_t n, const char *fmt, va_list ap);
int    puts(const char *s);
int    putchar(int c);
int    remove(const char *path);
int    rename(const char *from, const char *to);
#endif
