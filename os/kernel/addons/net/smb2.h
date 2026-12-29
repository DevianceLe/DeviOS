/* smb2.h -- an SMB2/3 client for reading shares (smbfs.ko, docs/netmount.md): guest or anonymous sign-in, dialects 2.1, 3.0, 3.0.2 and 3.1.1,
 * reads of up to a megabyte at a time (multi-credit), listings, sizes.  No writing, no signing, no encryption: what a read-only guest share needs.
 * Written here from Microsoft's open specifications MS-SMB2 and MS-NLMP; no code of another project is in it.
 *
 * Portable: klib.h only.  The connection itself is the caller's (struct smb2_io):  One request at a time per connection: the caller holds its
 * lock. */
#ifndef SMB2_H
#define SMB2_H
#include <stdint.h>
#include <stddef.h>
#include "klib.h"

#define SMB2_CHUNK   (1024 * 1024)                  /* the largest read in one request */
#define SMB2_BUF     (SMB2_CHUNK + 65536)
#define SMB2_OUT     8192

struct smb2_io {
    void *ctx;
    int  (*open)(void *ctx, uint32_t ip, uint16_t port, uint32_t ms);   /* TCP to ip (as smb2_conn.ip): 0 or -errno */
    long (*send)(void *ctx, const void *b, size_t n);                  /* all n bytes, or -errno */
    long (*recv)(void *ctx, void *b, size_t n, uint32_t ms);           /* > 0, 0 the other side closed, -errno (-ETIMEDOUT) */
    void (*shut)(void *ctx);
    void (*random)(void *b, size_t n);
};
struct smb2_fid { uint64_t p, v; };
struct smb2_attr { uint64_t size, alloc; int64_t mtime, atime, ctime; uint32_t attrs; int dir; };      /* times in UNIX seconds */
struct smb2_conn {
    struct smb2_io io;
    uint32_t ip;                                    /* a.b.c.d as a << 24 | b << 16 | c << 8 | d (net.h's order) */
    uint16_t port;
    char host[64], share[96];                       /* as they go into the tree's name: \\host\share */
    int up, guest;
    uint16_t dialect, caps_mtu;
    uint64_t mid, sid;
    uint32_t tid, credits, max_read, max_trans, status, gen;     /* gen: +1 at every new session: file ids of before are gone */
    uint8_t *in, *out;                              /* one answer (SMB2_BUF), one request (SMB2_OUT: no writes, only names) */
    char name[1024];                                /* a name of a listing */
};
int  smb2_init(struct smb2_conn *c);                /* the buffers: 0 or -ENOMEM */
void smb2_free(struct smb2_conn *c);
int  smb2_connect(struct smb2_conn *c, uint32_t ms);   /* negotiate, sign in, the share: 0 or -errno */
void smb2_drop(struct smb2_conn *c);                /* the connection goes; the next call connects anew */
/* kind: 0 a file or a folder, 1 a folder, 2 a file.  path: UTF-8, '/' between the parts, no leading '/'; "" is the share's root */
int  smb2_open(struct smb2_conn *c, const char *path, int kind, struct smb2_fid *f, struct smb2_attr *a);
int  smb2_close(struct smb2_conn *c, const struct smb2_fid *f);
long smb2_read(struct smb2_conn *c, const struct smb2_fid *f, uint64_t off, void *b, uint32_t n);   /* bytes (0 at the end) or -errno */
typedef int (*smb2_each)(void *arg, const char *name, const struct smb2_attr *a);                    /* nonzero stops */
int  smb2_list(struct smb2_conn *c, const struct smb2_fid *d, int first, smb2_each each, void *arg);  /* 1: more to come, 0: the end, -errno */
int  smb2_fsinfo(struct smb2_conn *c, const struct smb2_fid *f, uint64_t *bsize, uint64_t *blocks, uint64_t *bavail);
int  smb2_errno(uint32_t status);
#define SMB2_GONE(e) ((e) == -EPIPE || (e) == -ECONNRESET || (e) == -ETIMEDOUT || (e) == -ENOTCONN || (e) == -ECONNABORTED)
#endif
