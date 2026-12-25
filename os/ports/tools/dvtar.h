/* dvtar.h -- the pieces of dvtar (ports/tools/) that its files share.
 *
 * dvtar unpacks upstream source tarballs inside DeviOS: .tar, .tar.gz
 * (dv_gz.c: RFC 1952 + its own inflate, RFC 1951) and .tar.xz (dv_xz.c: the
 * .xz container + its own LZMA2/LZMA decoder), with SHA-256, CRC32 and CRC64
 * in dv_hash.c.  dvtar.c is the command line and the tar reader/writer.
 *
 * Written against compiler/rt.h only (compiler/runtime.c in the OS,
 * ports/tools/rt_host.c on the PC), in C dialect: no floating
 * point, no VLAs.  Everything streams: the input is read in 1 MiB pieces and
 * the decoders hand their output to sink_write() as they go. */
#ifndef DVTAR_H
#define DVTAR_H
#include "rt.h"

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long u64;

/* ---- input: a file read in big pieces (dvtar.c) */
#define DV_IN_CAP   (1ul << 20)
#define DV_IN_SLACK 256ul           /* readable bytes past the end of buf (the LZMA decoder may look ahead) */

struct inbuf {
    int fd;
    int eof;                        /* the file has no more bytes */
    u8 *buf;                        /* DV_IN_CAP + DV_IN_SLACK bytes */
    u64 pos, len;                   /* buf[pos..len): read, not yet used */
    u64 base;                       /* file offset of buf[0] */
};

void in_init(struct inbuf *in, int fd);
u64  in_need(struct inbuf *in, u64 n);       /* n bytes at buf + pos (n <= DV_IN_CAP); fewer only at the end */
int  in_byte(struct inbuf *in);              /* the next byte, or -1 at the end */
u64  in_offset(struct inbuf *in);            /* bytes used so far */

/* ---- output: the decoders' bytes go to the tar reader (dvtar.c) */
void sink_write(const u8 *p, u64 n);

/* ---- errors: "dvtar: <input>: <what>[<more>]", exit 1 (dvtar.c) */
_Noreturn void dv_fail(const char *what, const char *more);
_Noreturn void dv_failx(const char *what, u64 hexval);  /* "...<what><hex>" */

/* ---- small helpers (dvtar.c) */
void dv_copy(void *d, const void *s, u64 n);
void dv_move(void *d, const void *s, u64 n);
void dv_zero(void *d, u64 n);

/* ---- checks (dv_hash.c) */
u32  crc32_update(u32 crc, const u8 *p, u64 n);   /* start with 0; the result is the CRC */
u64  crc64_update(u64 crc, const u8 *p, u64 n);   /* ECMA-182 as xz uses it; start with 0 */
struct sha256 { u32 h[8]; u8 blk[64]; u64 len; };
void sha256_init(struct sha256 *s);
void sha256_update(struct sha256 *s, const u8 *p, u64 n);
void sha256_final(struct sha256 *s, u8 out[32]);

/* ---- decoders: they read in, call sink_write, and dv_fail on any error */
void gz_decode(struct inbuf *in);            /* dv_gz.c: one or more gzip members */
void xz_decode(struct inbuf *in);            /* dv_xz.c: one or more .xz streams */

#endif /* DVTAR_H */
