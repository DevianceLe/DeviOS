/* asld.h -- shared by the OS's assembler (as_*.c) and linker (ld_*.c).
 *
 * Both tools are written in the plain C that the round-start compiler accepts
 * (no function-like macros, no designated initializers, no compound literals,
 * no anonymous members, no variadic definitions, no structs by value, no
 * system headers), so the OS can build them with its own compiler.
 *
 * They touch the outside world only through the six aio_* calls below:
 * compiler/asld_host.c implements them over libc for hostas/hostld on the PC,
 * and the OS runtime implements them for /bin/as and /bin/ld.  Each tool
 * defines main(argc, argv). */
#ifndef ASLD_H
#define ASLD_H

typedef unsigned char      u8;
typedef unsigned short     u16;
typedef unsigned int       u32;
typedef unsigned long long u64;
typedef signed char        i8;
typedef short              i16;
typedef int                i32;
typedef long long          i64;

/* ---- the I/O interface (asld_host.c on the PC, the OS runtime in the OS) ---- */
long  aio_open(const char *path, int write);        /* write=0 read, 1 create/truncate, 2 the same for an
                                                       executable (the PC sets mode 0777 & ~umask); fd >= 0 or -1 */
long  aio_read(long fd, void *buf, long n);          /* bytes read, 0 at the end, -1 on an error */
long  aio_write(long fd, const void *buf, long n);   /* fd 1 = stdout, 2 = stderr */
long  aio_close(long fd);
void  aio_exit(int code);                            /* never returns */
void *aio_alloc(unsigned long n);                    /* zeroed, 16-byte aligned, never freed; 0 = no memory */

/* ---- memory (a bump arena over aio_alloc; nothing is freed) ---- */
void *xalloc(u64 n);                                 /* zeroed; exits on out of memory */
void *xgrow(void *p, u64 oldsize, u64 newsize);      /* a bigger zeroed copy */
char *xstrdup(const char *s);
char *xstrndup(const char *s, u64 n);

/* ---- strings and bytes ---- */
u64   xstrlen(const char *s);
int   xstrcmp(const char *a, const char *b);
int   xstrncmp(const char *a, const char *b, u64 n);
int   xstrncasecmp(const char *a, const char *b, u64 n);
int   xmemcmp(const void *a, const void *b, u64 n);
void  xmemcpy(void *d, const void *s, u64 n);
void  xmemset(void *d, int c, u64 n);
int   xtolower(int c);
char *xstrcat3(const char *a, const char *b, const char *c);   /* a new string a+b+c */
char *fmt_u64(char *out, u64 v);                     /* decimal; returns out */
char *fmt_i64(char *out, i64 v);
char *fmt_hex(char *out, u64 v, int digits);         /* lower-case hex, at least digits wide */
/* a path without its folders */
static inline const char *asld_basename(const char *p)
{
    const char *b = p;
    for (; *p; p++) if (*p == '/') b = p + 1;
    return b;
}
int   parse_u64(const char *s, u64 *out);            /* C-style: 0x.., 0.., decimal; 1 if all of s was a number */

/* ---- files and messages ---- */
char *read_file(const char *path, u64 *len);         /* whole file, NUL-terminated; 0 if it cannot be read */
int   write_file(const char *path, const void *buf, u64 len);   /* 0 on success */
int   write_file_exec(const char *path, const void *buf, u64 len);   /* the same, an executable */
void  out_str(long fd, const char *s);
void  die(const char *a, const char *b, const char *c);           /* "a b c" on stderr, exit 1 */

/* ---- a growable byte buffer ---- */
typedef struct Buf Buf;
struct Buf {
    u8  *p;
    u64  len;
    u64  cap;
};
void  buf_reserve(Buf *b, u64 extra);
void  buf_put(Buf *b, const void *d, u64 n);
void  buf_byte(Buf *b, int c);
void  buf_zero(Buf *b, u64 n);
void  buf_fill(Buf *b, int c, u64 n);
void  buf_le(Buf *b, u64 v, int n);                  /* n little-endian bytes of v */
void  buf_str(Buf *b, const char *s);                /* without the NUL */
void  put_le(u8 *p, u64 v, int n);
u64   get_le(const u8 *p, int n);

/* ---- a string-keyed hash map (keys are copied) ---- */
typedef struct Map Map;
struct Map {
    char **keys;
    u32   *hashes;
    void **vals;
    u32    cap;
    u32    n;
};
u32   map_hash(const char *k, u64 kl);
void *map_get(Map *m, const char *k, u64 kl);        /* 0 if absent */
void  map_put(Map *m, const char *k, u64 kl, void *v);

#endif /* ASLD_H */
