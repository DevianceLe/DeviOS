/* smb2.c -- the SMB2/3 client of smb2.h: the messages of MS-SMB2 over direct TCP (port 445), the sign-in of MS-NLMP as anonymous (Samba's
 * and Windows' guest shares let it in; "guest ok = yes").  No word of it goes to the log: smbfs.c says what happened, without names. */
#include "smb2.h"

enum { C_NEGOTIATE = 0, C_SESSION_SETUP = 1, C_TREE_CONNECT = 3, C_CREATE = 5, C_CLOSE = 6, C_READ = 8, C_ECHO = 13, C_QUERY_DIRECTORY = 14,
       C_QUERY_INFO = 16 };
#define ST_OK            0x00000000u
#define ST_PENDING       0x00000103u
#define ST_MORE          0xC0000016u                /* more processing required: the sign-in's second step */
#define ST_NO_MORE_FILES 0x80000006u
#define ST_EOF           0xC0000011u
#define F_ASYNC          0x00000002u
#define F_RESPONSE       0x00000001u
#define CAP_LARGE_MTU    0x00000004u
#define NTLM_FLAGS       0xA0088205u                /* unicode, target, NTLM, always sign, extended session security, 128, 56 */
#define NTLM_ANON        0x00000800u
#define READ_ACCESS      0x00120089u                /* FILE_GENERIC_READ: data, attributes, EAs, read control, synchronize */
#define FT_UNIX          116444736000000000ull      /* 1601-01-01 to 1970-01-01 in 100 ns */

static void w16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void w32(uint8_t *p, uint32_t v) { w16(p, v); w16(p + 2, v >> 16); }
static void w64(uint8_t *p, uint64_t v) { w32(p, (uint32_t)v); w32(p + 4, (uint32_t)(v >> 32)); }
static uint32_t r16(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8; }
static uint32_t r32(const uint8_t *p) { return r16(p) | r16(p + 2) << 16; }
static uint64_t r64(const uint8_t *p) { return (uint64_t)r32(p) | (uint64_t)r32(p + 4) << 32; }
static int64_t ft_unix(uint64_t ft) { return ft > FT_UNIX ? (int64_t)((ft - FT_UNIX) / 10000000u) : 0; }

int smb2_errno(uint32_t s)
{
    switch (s) {
    case ST_OK: return 0;
    case 0xC000000Fu: case 0xC0000034u: case 0xC000003Au: case 0xC00000CCu: return -ENOENT;   /* no such file, name or path not found, bad share name */
    case 0xC0000022u: case 0xC000006Du: case 0xC0000015u: return -EACCES;                    /* access denied, logon failure */
    case 0xC0000103u: return -ENOTDIR;
    case 0xC00000BAu: return -EISDIR;
    case 0xC0000033u: case 0xC000000Du: return -EINVAL;
    case 0xC0000017u: case 0xC000009Au: return -ENOMEM;
    case 0xC0000203u: case 0xC00000C9u: case 0xC000035Cu: case 0xC0000128u: case 0xC0000008u: return -ECONNABORTED;   /* session or share gone, handle gone */
    case 0xC00000BBu: case 0xC0000002u: return -EOPNOTSUPP;
    default: return -EIO;
    }
}

/* ------------------------------------------------------------ messages */
static uint8_t *msg(struct smb2_conn *c, uint32_t cmd)              /* the header of a request; its body comes after */
{
    uint8_t *h = c->out + 4;
    memset(h, 0, 64);
    h[0] = 0xFE; h[1] = 'S'; h[2] = 'M'; h[3] = 'B';
    w16(h + 4, 64);
    w16(h + 6, 1);                                                  /* credit charge */
    w16(h + 12, cmd);
    w16(h + 14, 64);                                                /* credits asked for: big reads need 16 each */
    w32(h + 36, c->tid);
    w64(h + 40, c->sid);
    return h + 64;
}
static long recv_all(struct smb2_conn *c, uint8_t *b, size_t n, uint32_t ms)
{
    size_t at = 0;
    while (at < n) {
        long k = c->io.recv(c->io.ctx, b + at, n - at, ms);
        if (k <= 0) return k ? k : -ECONNRESET;
        at += (size_t)k;
    }
    return 0;
}
/* send the request (body of len bytes, charge credits), wait for its answer in c->in; 0, or -errno for the connection (the status is c->status) */
static int xchg(struct smb2_conn *c, size_t len, uint32_t charge)
{
    uint8_t *h = c->out + 4, nb[4];
    size_t n = 64 + len;
    uint64_t mid = c->mid;
    if (!c->caps_mtu || !charge) charge = 1;
    w16(h + 6, c->dialect == 0x0202 ? 0 : charge);
    w64(h + 24, mid);
    c->mid += charge;
    c->credits = c->credits > charge ? c->credits - charge : 0;
    c->out[0] = 0; c->out[1] = (uint8_t)(n >> 16); c->out[2] = (uint8_t)(n >> 8); c->out[3] = (uint8_t)n;
    long r = c->io.send(c->io.ctx, c->out, n + 4);
    if (r < 0) return (int)r;
    for (;;) {
        if ((r = recv_all(c, nb, 4, 30000))) return (int)r;
        size_t l = (size_t)nb[1] << 16 | (size_t)nb[2] << 8 | nb[3];
        if (nb[0] || l < 64 || l > SMB2_BUF) return -EPROTO;
        if ((r = recv_all(c, c->in, l, 30000))) return (int)r;
        const uint8_t *a = c->in;
        if (a[0] != 0xFE || a[1] != 'S' || a[2] != 'M' || a[3] != 'B' || !(r32(a + 16) & F_RESPONSE)) return -EPROTO;
        c->credits += r16(a + 14);
        c->status = r32(a + 8);
        if (r64(a + 24) != mid) continue;                           /* an oplock break or a late answer: not ours */
        if (c->status == ST_PENDING && (r32(a + 16) & F_ASYNC)) continue;     /* the real answer follows */
        if (r16(a + 12) != r16(h + 12)) return -EPROTO;
        return 0;
    }
}
static const uint8_t *body(struct smb2_conn *c) { return c->in + 64; }
/* UTF-8 to UTF-16LE with '/' as '\'; the bytes written, or -ENAMETOOLONG / -EILSEQ */
static int utf16(uint8_t *o, size_t cap, const char *s)
{
    size_t n = 0;
    const uint8_t *p = (const uint8_t *)s;
    while (*p) {
        uint32_t u = *p++;
        int more = u >= 0xF0 ? 3 : u >= 0xE0 ? 2 : u >= 0xC0 ? 1 : 0;
        if (u >= 0x80 && !more) return -EILSEQ;
        if (more) u &= 0x3F >> more;
        for (; more; more--) { if ((*p & 0xC0) != 0x80) return -EILSEQ; u = u << 6 | (*p++ & 0x3F); }
        if (u == '/') u = '\\';
        if (u >= 0x10000) {
            if (n + 4 > cap) return -ENAMETOOLONG;
            u -= 0x10000;
            w16(o + n, 0xD800 | (u >> 10)); w16(o + n + 2, 0xDC00 | (u & 0x3FF));
            n += 4;
        } else {
            if (n + 2 > cap) return -ENAMETOOLONG;
            w16(o + n, u);
            n += 2;
        }
    }
    return (int)n;
}
static int utf8(char *o, size_t cap, const uint8_t *p, size_t bytes)  /* UTF-16LE to UTF-8: 0, or -1 when it does not fit */
{
    size_t n = 0;
    for (size_t i = 0; i + 2 <= bytes; i += 2) {
        uint32_t u = r16(p + i);
        if (u >= 0xD800 && u < 0xDC00 && i + 3 < bytes) { uint32_t l = r16(p + i + 2); if (l >= 0xDC00 && l < 0xE000) { u = 0x10000 + ((u - 0xD800) << 10) + (l - 0xDC00); i += 2; } }
        char b[4];
        int k = u < 0x80 ? (b[0] = (char)u, 1) : u < 0x800 ? (b[0] = (char)(0xC0 | u >> 6), b[1] = (char)(0x80 | (u & 0x3F)), 2) :
                u < 0x10000 ? (b[0] = (char)(0xE0 | u >> 12), b[1] = (char)(0x80 | (u >> 6 & 0x3F)), b[2] = (char)(0x80 | (u & 0x3F)), 3) :
                (b[0] = (char)(0xF0 | u >> 18), b[1] = (char)(0x80 | (u >> 12 & 0x3F)), b[2] = (char)(0x80 | (u >> 6 & 0x3F)), b[3] = (char)(0x80 | (u & 0x3F)), 4);
        if (n + (size_t)k + 1 > cap) return -1;
        memcpy(o + n, b, (size_t)k);
        n += (size_t)k;
    }
    o[n] = 0;
    return 0;
}

/* ------------------------------------------------------------ the connection */
int smb2_init(struct smb2_conn *c)
{
    c->in = kmalloc(SMB2_BUF);
    c->out = kmalloc(SMB2_OUT + 4);
    if (!c->in || !c->out) { smb2_free(c); return -ENOMEM; }
    return 0;
}
void smb2_free(struct smb2_conn *c)
{
    smb2_drop(c);
    kmfree(c->in);
    kmfree(c->out);
    c->in = c->out = 0;
}
void smb2_drop(struct smb2_conn *c)
{
    if (c->up) c->io.shut(c->io.ctx);
    c->up = 0;
}
static int negotiate(struct smb2_conn *c)
{
    static const uint16_t dial[] = { 0x0210, 0x0300, 0x0302, 0x0311 };
    uint8_t *b = msg(c, C_NEGOTIATE);
    memset(b, 0, 48 + 8 + 38);
    w16(b, 36);
    w16(b + 2, 4);
    w16(b + 4, 1);                                                  /* signing enabled, not required */
    w32(b + 8, CAP_LARGE_MTU);
    c->io.random(b + 12, 16);                                       /* the client's GUID */
    w32(b + 28, 64 + 48);                                           /* the negotiate contexts (3.1.1), 8-aligned from the header */
    w16(b + 32, 1);
    for (int i = 0; i < 4; i++) w16(b + 36 + 2 * i, dial[i]);
    uint8_t *x = b + 48;                                            /* SMB2_PREAUTH_INTEGRITY_CAPABILITIES: SHA-512 and a salt */
    w16(x, 1);
    w16(x + 2, 38);
    w16(x + 8, 1);
    w16(x + 10, 32);
    w16(x + 12, 1);
    c->io.random(x + 14, 32);
    c->mid = 0;
    c->credits = 1;
    int r = xchg(c, 48 + 8 + 38, 1);
    if (r) return r;
    if (c->status) return smb2_errno(c->status);
    const uint8_t *a = body(c);
    if (r16(a) != 65) return -EPROTO;
    c->dialect = (uint16_t)r16(a + 4);
    if (c->dialect != 0x0210 && c->dialect != 0x0300 && c->dialect != 0x0302 && c->dialect != 0x0311) return -EPROTONOSUPPORT;
    c->caps_mtu = (r32(a + 24) & CAP_LARGE_MTU) != 0;
    c->max_trans = r32(a + 28);
    c->max_read = r32(a + 32);
    if (c->max_read > SMB2_CHUNK) c->max_read = SMB2_CHUNK;
    if (!c->caps_mtu || c->max_read < 4096) c->max_read = c->max_read < 4096 ? 4096 : 65536;
    if (c->max_trans > 65536 || !c->caps_mtu) c->max_trans = 65536;
    return 0;
}
static int session(struct smb2_conn *c)
{
    uint8_t *b = msg(c, C_SESSION_SETUP), *t;
    memset(b, 0, 24 + 32);
    w16(b, 25);
    b[3] = 1;
    w16(b + 12, 64 + 24);
    w16(b + 14, 32);
    t = b + 24;                                                     /* NTLMSSP NEGOTIATE, raw (no SPNEGO around it, as Linux's RawNTLMSSP) */
    memcpy(t, "NTLMSSP", 8);
    w32(t + 8, 1);
    w32(t + 12, NTLM_FLAGS);
    c->sid = 0;
    int r = xchg(c, 24 + 32, 1);
    if (r) return r;
    if (c->status != ST_MORE) return c->status ? smb2_errno(c->status) : -EPROTO;
    c->sid = r64(c->in + 40);
    const uint8_t *a = body(c);
    size_t so = r16(a + 4), sl = r16(a + 6);
    if (so < 72 || so + sl > SMB2_BUF || sl < 32 || memcmp(c->in + so, "NTLMSSP", 8) || r32(c->in + so + 8) != 2) return -EPROTO;
    uint32_t flags = (r32(c->in + so + 20) & NTLM_FLAGS) | NTLM_ANON | 1;
    b = msg(c, C_SESSION_SETUP);                                    /* NTLMSSP AUTHENTICATE, anonymous: one zero byte of LM answer, everything else empty */
    memset(b, 0, 24 + 65);
    w16(b, 25);
    b[3] = 1;
    w16(b + 12, 64 + 24);
    w16(b + 14, 65);
    t = b + 24;
    memcpy(t, "NTLMSSP", 8);
    w32(t + 8, 3);
    w16(t + 12, 1); w16(t + 14, 1); w32(t + 16, 64);               /* LmChallengeResponse */
    for (int i = 20; i < 60; i += 8) w32(t + i + 4, 65);            /* NT answer, domain, user, workstation, session key: empty, after it */
    w32(t + 60, flags);
    if ((r = xchg(c, 24 + 65, 1))) return r;
    if (c->status) return smb2_errno(c->status);
    c->guest = (r16(body(c) + 2) & 3) != 0;                         /* IS_GUEST or IS_NULL: no signing is asked of us */
    return 0;
}
static int tree(struct smb2_conn *c)
{
    char name[180];
    uint8_t *b = msg(c, C_TREE_CONNECT);
    ksnprintf(name, sizeof name, "\\\\%s\\%s", c->host, c->share);
    int n = utf16(b + 8, 512, name);
    if (n < 0) return n;
    w16(b, 9);
    w16(b + 4, 64 + 8);
    w16(b + 6, (uint32_t)n);
    int r = xchg(c, 8 + (size_t)n, 1);
    if (r) return r;
    if (c->status) return smb2_errno(c->status);
    const uint8_t *a = body(c);
    if (a[2] != 1) return -ENOTDIR;                                 /* not a disk share */
    if (r32(a + 4) & 0x8000) return -EACCES;                        /* it wants encryption: not for guests */
    c->tid = r32(c->in + 36);
    return 0;
}
int smb2_connect(struct smb2_conn *c, uint32_t ms)
{
    smb2_drop(c);
    int r = c->io.open(c->io.ctx, c->ip, c->port ? c->port : 445, ms);
    if (r) return r;
    c->up = 1;
    c->tid = 0;
    c->sid = 0;
    if ((r = negotiate(c)) || (r = session(c)) || (r = tree(c))) { smb2_drop(c); return r; }
    c->gen++;
    return 0;
}

/* ------------------------------------------------------------ files */
/* creation, access, write, change times; then end of file and size on disk (CREATE's answer has them the other way round); attributes */
static void attrs_of(struct smb2_attr *a, const uint8_t *p, int create)
{
    a->ctime = ft_unix(r64(p + 24));
    a->atime = ft_unix(r64(p + 8));
    a->mtime = ft_unix(r64(p + 16));
    a->size = r64(p + (create ? 40 : 32));
    a->alloc = r64(p + (create ? 32 : 40));
    a->attrs = r32(p + 48);
    a->dir = (a->attrs & 0x10) != 0;
}
int smb2_open(struct smb2_conn *c, const char *path, int kind, struct smb2_fid *f, struct smb2_attr *a)
{
    if (!c->up) return -ENOTCONN;
    uint8_t *b = msg(c, C_CREATE);
    memset(b, 0, 57);
    int n = utf16(b + 56, SMB2_OUT - 64 - 64, path);
    if (n < 0) return n;
    w16(b, 57);
    w32(b + 4, 2);                                                  /* impersonation */
    w32(b + 24, READ_ACCESS);
    w32(b + 32, 7);                                                 /* others may read, write and delete it meanwhile */
    w32(b + 36, 1);                                                 /* open what is there */
    w32(b + 40, kind == 1 ? 0x1 : kind == 2 ? 0x40 : 0);            /* a folder / not a folder */
    w16(b + 44, 64 + 56);
    w16(b + 46, (uint32_t)n);
    int r = xchg(c, 56 + (size_t)(n ? n : 1), 1);
    if (r) return r;
    if (c->status) return smb2_errno(c->status);
    const uint8_t *p = body(c);
    if (r16(p) != 89) return -EPROTO;
    f->p = r64(p + 64);
    f->v = r64(p + 72);
    if (a) attrs_of(a, p + 8, 1);
    return 0;
}
int smb2_close(struct smb2_conn *c, const struct smb2_fid *f)
{
    if (!c->up) return -ENOTCONN;
    uint8_t *b = msg(c, C_CLOSE);
    memset(b, 0, 24);
    w16(b, 24);
    w64(b + 8, f->p);
    w64(b + 16, f->v);
    int r = xchg(c, 24, 1);
    return r ? r : smb2_errno(c->status);
}
long smb2_read(struct smb2_conn *c, const struct smb2_fid *f, uint64_t off, void *buf, uint32_t n)
{
    if (!c->up) return -ENOTCONN;
    if (n > c->max_read) n = c->max_read;
    uint32_t charge = (n + 65535) / 65536;
    if (c->caps_mtu && charge > c->credits && c->credits) { charge = c->credits; n = charge * 65536; }   /* fewer credits than wanted: a smaller read */
    uint8_t *b = msg(c, C_READ);
    memset(b, 0, 49);
    w16(b, 49);
    b[2] = 0x50;
    w32(b + 4, n);
    w64(b + 8, off);
    w64(b + 16, f->p);
    w64(b + 24, f->v);
    int r = xchg(c, 49, charge);
    if (r) return r;
    if (c->status == ST_EOF) return 0;
    if (c->status) return smb2_errno(c->status);
    const uint8_t *p = body(c);
    uint32_t at = p[2], len = r32(p + 4);
    if (r16(p) != 17 || len > n || at + (size_t)len > SMB2_BUF) return -EPROTO;
    memcpy(buf, c->in + at, len);
    return len;
}
int smb2_list(struct smb2_conn *c, const struct smb2_fid *d, int first, smb2_each each, void *arg)
{
    char *name = c->name;
    struct smb2_attr a;
    if (!c->up) return -ENOTCONN;
    uint8_t *b = msg(c, C_QUERY_DIRECTORY);
    memset(b, 0, 34);
    w16(b, 33);
    b[2] = 0x01;                                                    /* FileDirectoryInformation */
    b[3] = first ? 0x01 : 0;                                        /* from the start */
    w64(b + 8, d->p);
    w64(b + 16, d->v);
    w16(b + 24, 64 + 32);
    w16(b + 26, 2);
    w16(b + 32, '*');
    w32(b + 28, c->max_trans < 65536 ? c->max_trans : 65536);
    int r = xchg(c, 34, 1);
    if (r) return r;
    if (c->status == ST_NO_MORE_FILES) return 0;
    if (c->status) return smb2_errno(c->status);
    const uint8_t *p = body(c);
    size_t o = r16(p + 2), l = r32(p + 4);
    if (o + l > SMB2_BUF) return -EPROTO;
    const uint8_t *e = c->in + o, *end = e + l;
    while (e + 64 <= end) {
        uint32_t next = r32(e), nl = r32(e + 60);
        if (e + 64 + nl > end) return -EPROTO;
        if (!utf8(name, sizeof c->name, e + 64, nl) && strcmp(name, ".") && strcmp(name, "..")) {
            attrs_of(&a, e + 8, 0);
            if (each(arg, name, &a)) return 1;
        }
        if (!next) break;
        e += next;
    }
    return 1;
}
int smb2_fsinfo(struct smb2_conn *c, const struct smb2_fid *f, uint64_t *bsize, uint64_t *blocks, uint64_t *bavail)
{
    if (!c->up) return -ENOTCONN;
    uint8_t *b = msg(c, C_QUERY_INFO);
    memset(b, 0, 41);
    w16(b, 41);
    b[2] = 2;                                                       /* the file system: */
    b[3] = 7;                                                       /* FileFsFullSizeInformation */
    w32(b + 4, 64);
    w64(b + 24, f->p);
    w64(b + 32, f->v);
    int r = xchg(c, 41, 1);
    if (r) return r;
    if (c->status) return smb2_errno(c->status);
    const uint8_t *p = body(c);
    size_t o = r16(p + 2), l = r32(p + 4);
    if (l < 32 || o + l > SMB2_BUF) return -EPROTO;
    const uint8_t *s = c->in + o;
    *bsize = (uint64_t)r32(s + 24) * r32(s + 28);
    *blocks = r64(s);
    *bavail = r64(s + 8);
    return 0;
}
