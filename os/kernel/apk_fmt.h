/* apk_fmt.h -- Alpine's package formats, read by DeviOS (docs/packages-alpine.md sections 2 and
 * 3).  Pure functions over the caller's buffers: the gzip members of .apk files and
 * APKINDEX.tar.gz, tar with PAX headers, Alpine's RSA keys and signatures, .PKGINFO, APKINDEX
 * records, dependencies and apk-tools' version order.  apk.c uses them. */
#ifndef APK_FMT_H
#define APK_FMT_H
#include <stdint.h>
#include <stddef.h>

#define APK_PATH_MAX 512

/* ------------------------------------------------------------ versions */
/* apk-tools' order: -1, 0 or 1; 2 when either is not a valid version */
int apk_vercmp(const char *a, size_t an, const char *b, size_t bn);

#define APK_OP_ANY   0
#define APK_OP_EQ    1
#define APK_OP_LT    2
#define APK_OP_GT    4
#define APK_OP_FUZZY 8                  /* "~": the version starts with this one */
/* 1 when version ver satisfies "op want" */
int apk_ver_ok(const char *ver, size_t vn, int op, const char *want, size_t wn);

/* --------------------------------------------------------- dependencies */
struct apk_dep {
    const char *name;                   /* "zlib", "so:libz.so.1", "cmd:sh", "/bin/sh" */
    size_t nlen;
    const char *ver;                    /* after the operator, or 0 */
    size_t vlen;
    int op;                             /* APK_OP_* */
    int conflict;                       /* "!name" */
};
/* the next entry of a space-separated list ("D:", "p:", "i:", .PKGINFO's
 * depend/provides): 1 and *d filled, 0 at the end, -EINVAL on a bad one.
 * In provides, "name=ver" is a versioned provide (op APK_OP_EQ). */
int apk_dep_next(const char **s, const char *end, struct apk_dep *d);

/* ---------------------------------------------------------------- base64 */
/* decoded length, or -EINVAL / -ENOSPC */
long apk_b64dec(const char *s, size_t n, uint8_t *out, size_t cap);

/* ------------------------------------------------------------------ tar */
struct apk_tar {
    const uint8_t *p;
    size_t n, off;
    int hdr_only;                       /* streaming: the last header's data need not be in p */
};
struct apk_tent {
    char name[APK_PATH_MAX];            /* without a leading "./" */
    char link[APK_PATH_MAX];            /* symlink or hard link target */
    int type;                           /* '0' file, '1' hard link, '2' symlink, '5' directory, ... */
    uint32_t mode, uid, gid;
    uint64_t size, mtime;
    const uint8_t *data;                /* size bytes inside the buffer */
    char sha1[41];                      /* PAX APK-TOOLS.checksum.SHA1 (hex), or "" */
};
/* 1 entry, 0 at the end (end blocks, or the end of a tar without them, as in
 * Alpine's signature members), -EINVAL on a broken or hostile header.  PAX
 * ('x', 'g') and GNU long-name ('L', 'K') entries are consumed here. */
int apk_tar_next(struct apk_tar *t, struct apk_tent *e);

/* ------------------------------------------------- streaming gzip, big files */
typedef long (*apk_rd_fn)(void *arg, uint8_t *buf, size_t cap);    /* bytes, 0 at the end, or -errno */
typedef int (*apk_wr_fn)(void *arg, const uint8_t *p, size_t n);  /* 0, or -errno to stop */
/* inflate the gzip member that rd gives, handing its bytes to wr in pieces
 * (at most 128 KiB each; 64 KiB input and 160 KiB window buffers, whatever
 * the size).  0, -EINVAL for a broken member, or rd's or wr's error.
 * *out_len: the bytes given to wr. */
int apk_gunzip(apk_rd_fn rd, void *rarg, apk_wr_fn wr, void *warg, uint64_t *out_len);

/* the tar entries of a stream, as they pass (for apk_gunzip's wr):
 * ent() at each entry's header (e->data 0), data() with its bytes in
 * pieces, then end().  Any nonzero return stops the stream with it. */
struct apk_tars {
    int (*ent)(void *arg, const struct apk_tent *e);
    int (*data)(void *arg, const uint8_t *p, size_t n);
    int (*end)(void *arg, const struct apk_tent *e);
    void *arg;
    /* the parser's own state */
    uint8_t *meta;                      /* PAX/long-name entries and the header (64 KiB) */
    size_t mlen, want;
    int state;
    uint64_t left, pad;
    struct apk_tent *e;
    int done;
};
int  apk_tars_init(struct apk_tars *s);
int  apk_tars_feed(void *s, const uint8_t *p, size_t n);   /* an apk_wr_fn */
void apk_tars_free(struct apk_tars *s);

/* ------------------------------------------------------- keys, signatures */
struct apk_key {
    char name[96];                      /* "alpine-devel@lists.alpinelinux.org-6165ee59.rsa.pub" */
    uint8_t n[512];
    size_t nlen;
    uint8_t e[8];
    size_t elen;
};
/* a PEM "PUBLIC KEY" (SubjectPublicKeyInfo, rsaEncryption): 0 or -EINVAL */
int apk_key_parse(struct apk_key *k, const char *name, const char *pem, size_t len);
/* RSA PKCS#1 v1.5 over data's SHA-1 (alg 1) or SHA-256 (alg 256): 0 good, -1 bad, -EINVAL */
int apk_key_verify(const struct apk_key *k, int alg, const void *data, size_t n, const uint8_t *sig, size_t slen);

/* --------------------------------------- signed files: .apk, APKINDEX.tar.gz */
#define APK_SIGS_MAX 4
struct apk_sig {
    char key[96];                       /* the key's file name */
    int alg;                            /* 1 (.SIGN.RSA.) or 256 (.SIGN.RSA256.) */
    const uint8_t *sig;                 /* inside sigtar */
    size_t slen;
};
struct apk_signed {
    struct apk_sig sigs[APK_SIGS_MAX];
    int nsigs;
    uint8_t *sigtar;                    /* member 1, inflated (kmalloc'd) */
    size_t sigtar_len;
    const uint8_t *body;                /* member 2 as stored: what the signature covers */
    size_t blen;
    uint8_t *btar;                      /* member 2, inflated (kmalloc'd) */
    size_t btar_len;
    const uint8_t *data;                /* the rest (an .apk's data member), as stored */
    size_t dlen;
};
/* split f into its members and inflate the first two (member 2 up to
 * max_body bytes).  0, or -errno with why filled. */
int apk_split(const uint8_t *f, size_t n, size_t max_body, struct apk_signed *s, char *why, size_t wcap);
void apk_signed_free(struct apk_signed *s);
/* the index of the first signature that one of keys[0..nk) verifies (SHA-256
 * signatures first), or -1 with why filled */
int apk_signed_check(const struct apk_signed *s, const struct apk_key *keys, int nk, char *why, size_t wcap);

/* ------------------------------------------------- .PKGINFO, "key = value" */
/* the next "key = value" line (comments and blank lines skipped): 1, or 0 at the end */
int apk_kv_next(const char **s, const char *end, const char **k, size_t *kl, const char **v, size_t *vl);

/* ----------------------------------------------------- APKINDEX records */
struct apk_pkg {
    const char *name, *ver, *arch, *desc, *url, *lic, *origin, *maint, *commit;
    const char *deps, *prov, *iif, *csum;   /* "" when absent */
    uint64_t size, isize, btime;
    int prio;                           /* k: provider priority */
    int repo;                           /* the caller's repository number */
};
/* parse APKINDEX text in place ('\n' becomes NUL; the strings point into
 * text, which must stay alive).  *out is kmalloc'd; returns the count or
 * -errno. */
int apk_index_parse(char *text, size_t n, int repo, struct apk_pkg **out);

#endif
