/* smbd_proto.c -- one connection of dv-smbd (smbd.h): the SMB2/3 messages of MS-SMB2 over direct TCP, answered one request (or one
 * compound) at a time on this worker's thread.  Dialects 2.0.2, 2.1, 3.0, 3.0.2 and 3.1.1 (the highest the client offers; SMB1's
 * multi-protocol NEGOTIATE only to move on to SMB2); guest and anonymous sessions only, so nothing is signed or sealed.  READ ONLY: every
 * write, delete, rename, create and attribute change is refused with STATUS_ACCESS_DENIED; what is not here is STATUS_NOT_SUPPORTED. */
#include "smbd.h"

enum { C_NEGOTIATE, C_SESSION_SETUP, C_LOGOFF, C_TREE_CONNECT, C_TREE_DISCONNECT, C_CREATE, C_CLOSE, C_FLUSH, C_READ, C_WRITE, C_LOCK,
       C_IOCTL, C_CANCEL, C_ECHO, C_QUERY_DIRECTORY, C_CHANGE_NOTIFY, C_QUERY_INFO, C_SET_INFO, C_OPLOCK_BREAK };
#define ST_OK                   0x00000000u
#define ST_BUFFER_OVERFLOW      0x80000005u
#define ST_NO_MORE_FILES        0x80000006u
#define ST_INVALID_INFO_CLASS   0xC0000003u
#define ST_INFO_LENGTH_MISMATCH 0xC0000004u
#define ST_INVALID_PARAMETER    0xC000000Du
#define ST_NO_SUCH_FILE         0xC000000Fu
#define ST_INVALID_DEVICE_REQ   0xC0000010u
#define ST_END_OF_FILE          0xC0000011u
#define ST_MORE_PROCESSING      0xC0000016u
#define ST_ACCESS_DENIED        0xC0000022u
#define ST_OBJECT_NAME_NOT_FOUND 0xC0000034u
#define ST_LOGON_FAILURE        0xC000006Du
#define ST_INSUFF_RESOURCES     0xC000009Au
#define ST_NOT_SUPPORTED        0xC00000BBu
#define ST_FILE_IS_A_DIRECTORY  0xC00000BAu
#define ST_NETWORK_NAME_DELETED 0xC00000C9u
#define ST_BAD_NETWORK_NAME     0xC00000CCu
#define ST_REQUEST_NOT_ACCEPTED 0xC00000D0u
#define ST_NOT_A_DIRECTORY      0xC0000103u
#define ST_TOO_MANY_OPENED      0xC000011Fu
#define ST_FILE_CLOSED          0xC0000128u
#define ST_FS_DRIVER_REQUIRED   0xC000019Cu
#define ST_USER_SESSION_DELETED 0xC0000203u
#define F_RESPONSE   0x1u
#define F_RELATED    0x4u
#define CAP_LARGE_MTU 0x4u
#define WRITE_ACCESS (0x2u | 0x4u | 0x10u | 0x40u | 0x100u | 0x10000u | 0x40000u | 0x80000u | 0x01000000u | 0x10000000u | 0x40000000u)
#define READ_GRANTED 0x001200A9u                     /* read data, EAs, attributes, control; traverse; synchronize */
#define CREDIT_CAP   2048u

struct sess { uint64_t id; int state, spnego, anon; uint8_t ch[8]; };     /* state 1: signing in, 2: signed in */
struct tree { uint32_t id; uint64_t sid; int share; };                      /* share -1: IPC$ */
struct ofile {
    int used, fd, dir;
    uint32_t gen, tid;
    uint64_t sid;
    int share, listed;
    char *real, *rel, *pat;
    struct dirlist dl;
};
struct conn {
    int fd;
    uint32_t ip;
    struct config *cfg;
    uint8_t *in, *out;
    size_t inlen, olen, prev;                        /* prev: where the compound's last answer starts (in out + 4), or (size_t)-1 */
    int truncated, negotiated, signed_in;
    uint16_t dialect, csec;
    uint32_t ccaps, credits, fgen, next_tid;
    uint8_t cguid[16];
    uint16_t cdial[16];
    int ncdial;
    uint64_t bytes;
    struct sess s[SMBD_SESSIONS];
    struct tree t[SMBD_TREES];
    struct ofile *f;
    int sf_ok, sf_fd;                                /* a READ alone in its frame: its data goes out by sendfile, after the answer */
    uint64_t sf_off, sf_len;
    uint64_t last_p, last_v, last_sid;               /* a compound's related requests: the ids of the one before, its status */
    uint32_t last_tid, last_status;
};
static uint8_t server_guid[16];

static uint32_t r16(const uint8_t *p) { return get_le16(p); }
static uint32_t r32(const uint8_t *p) { return get_le32(p); }
static uint64_t r64(const uint8_t *p) { return get_le64(p); }
static void w16(uint8_t *p, uint32_t v) { put_le16(p, (uint16_t)v); }
static void w32(uint8_t *p, uint32_t v) { put_le32(p, v); }
static void w64(uint8_t *p, uint64_t v) { put_le64(p, v); }

static void rnd(void *b, size_t n)
{
    if (dv_syscall(318, (long)b, (long)n, 0, 0, 0, 0) == (long)n) return;     /* getrandom */
    int fd = dv_open("/dev/urandom", 0, 0);
    if (fd >= 0) { dv_read(fd, b, n); dv_close(fd); }
}
static uint64_t now_ft(void) { uint64_t ms = clock_time_ms(); return (ms / 1000 + 11644473600ull) * 10000000ull + ms % 1000 * 10000; }

/* ------------------------------------------------------------ the wire */
static int send_all(int fd, const uint8_t *b, size_t n, int more)
{
    while (n) {
        long k = dv_syscall(44, fd, (long)b, (long)n, 0x4000 | more, 0, 0);    /* sendto, MSG_NOSIGNAL */
        if (k == -EINTR || k == -EAGAIN) continue;
        if (k <= 0) return -1;
        b += k;
        n -= (size_t)k;
    }
    return 0;
}
/* the READ's data, promised in the answer just sent: by sendfile, else (or when it stops) by pread and send; -1 when the file shrank */
static int send_file(struct conn *c)
{
    uint64_t off = c->sf_off, left = c->sf_len;
    int64_t o = (int64_t)off;
    while (left) {
        long k = dv_syscall(40, c->fd, c->sf_fd, (long)&o, (long)left, 0, 0);
        if (k == -EINTR || k == -EAGAIN) continue;
        if (k <= 0) break;
        left -= (uint64_t)k;
        off = (uint64_t)o;
    }
    while (left) {
        size_t want = left < SMBD_OUTBUF ? (size_t)left : SMBD_OUTBUF;
        long k = dv_syscall(NR_pread64, c->sf_fd, (long)c->out, (long)want, (long)off, 0, 0);
        if (k == -EINTR) continue;
        if (k <= 0 || send_all(c->fd, c->out, (size_t)k, 0)) return -1;
        left -= (uint64_t)k;
        off += (uint64_t)k;
    }
    return 0;
}
static int recv_all(int fd, uint8_t *b, size_t n)
{
    while (n) {
        long k = dv_read(fd, b, n);
        if (k == -EINTR || k == -EAGAIN) continue;
        if (k <= 0) return -1;
        b += k;
        n -= (size_t)k;
    }
    return 0;
}
static int wait_in(int fd, uint32_t ms)
{
    struct dv_pollfd p = { fd, DV_POLLIN, 0 };
    for (;;) {
        int r = dv_poll(&p, 1, (int)ms);
        if (r == -EINTR) continue;
        return r > 0 ? 0 : -1;
    }
}

/* ------------------------------------------------------------ tables */
static struct sess *sess_find(struct conn *c, uint64_t id)
{
    for (int i = 0; i < SMBD_SESSIONS; i++) if (c->s[i].id && c->s[i].id == id) return &c->s[i];
    return 0;
}
static struct tree *tree_find(struct conn *c, uint32_t id, uint64_t sid)
{
    for (int i = 0; i < SMBD_TREES; i++) if (c->t[i].id && c->t[i].id == id && c->t[i].sid == sid) return &c->t[i];
    return 0;
}
static void file_close(struct conn *c, struct ofile *f)
{
    (void)c;
    if (f->fd >= 0) dv_close(f->fd);
    kmfree(f->real); kmfree(f->rel); kmfree(f->pat);
    smbd_dir_free(&f->dl);
    memset(f, 0, sizeof *f);
    f->fd = -1;
}
static void files_of(struct conn *c, uint64_t sid, uint32_t tid, int all_trees)
{
    for (int i = 0; i < SMBD_FILES; i++)
        if (c->f[i].used && c->f[i].sid == sid && (all_trees || c->f[i].tid == tid)) file_close(c, &c->f[i]);
}
static void tree_drop(struct conn *c, struct tree *t)
{
    files_of(c, t->sid, t->id, 0);
    memset(t, 0, sizeof *t);
}
static void sess_drop(struct conn *c, struct sess *s)
{
    for (int i = 0; i < SMBD_TREES; i++) if (c->t[i].id && c->t[i].sid == s->id) tree_drop(c, &c->t[i]);
    files_of(c, s->id, 0, 1);
    if (s->state == 2) __atomic_fetch_sub(&smbd_cnt.sessions, 1, __ATOMIC_RELAXED);
    memset(s, 0, sizeof *s);
}
static struct ofile *file_get(struct conn *c, const uint8_t *fid, uint64_t sid, uint32_t tid, int related)
{
    uint64_t p = r64(fid), v = r64(fid + 8);
    if (related && p == ~0ull && v == ~0ull) { p = c->last_p; v = c->last_v; }
    if (p >= SMBD_FILES) return 0;
    struct ofile *f = &c->f[p];
    return f->used && f->gen == (uint32_t)v && (v >> 32) == 0 && f->sid == sid && f->tid == tid ? f : 0;
}

/* ------------------------------------------------------------ answers */
/* the info of FILE_* classes the answers share; times then sizes then attributes (FileNetworkOpenInformation's order) */
static void put_times(uint8_t *p, const struct fsinfo *fi) { w64(p, fi->ctime); w64(p + 8, fi->atime); w64(p + 16, fi->mtime); w64(p + 24, fi->chtime); }

static size_t neg_body(struct conn *c, uint8_t *b, uint16_t dialect, int contexts)
{
    uint32_t big = dialect != 0x0202 && dialect != 0x02FF;
    memset(b, 0, 64);
    w16(b, 65);
    w16(b + 2, 1);                                                  /* signing enabled, never required */
    w16(b + 4, dialect);
    memcpy(b + 8, server_guid, 16);
    w32(b + 24, big ? CAP_LARGE_MTU : 0);
    w32(b + 28, big ? SMBD_MAXTRANS : 65536);
    w32(b + 32, big ? SMBD_MAXREAD : 65536);
    w32(b + 36, SMBD_MAXWRITE);
    w64(b + 40, now_ft());
    size_t sl = smbd_spnego_hint(b + 64);
    w16(b + 56, 128);
    w16(b + 58, (uint32_t)sl);
    size_t n = 64 + sl;
    if (contexts) {                                                 /* 3.1.1: SMB2_PREAUTH_INTEGRITY_CAPABILITIES, SHA-512 and our salt */
        while ((64 + n) & 7) b[n++] = 0;
        w16(b + 6, 1);
        w32(b + 60, (uint32_t)(64 + n));
        uint8_t *x = b + n;
        memset(x, 0, 8 + 38);
        w16(x, 1);
        w16(x + 2, 38);
        w16(x + 8, 1);
        w16(x + 10, 32);
        w16(x + 12, 1);
        rnd(x + 14, 32);
        n += 8 + 38;
    }
    (void)c;
    return n;
}
static uint32_t do_negotiate(struct conn *c, const uint8_t *b, size_t len, uint8_t *o, size_t *ol)
{
    static const uint16_t ours[] = { 0x0311, 0x0302, 0x0300, 0x0210, 0x0202 };
    if (len < 36 || r16(b) != 36 || c->negotiated) return ST_INVALID_PARAMETER;
    uint32_t dc = r16(b + 2);
    if (!dc || 36 + 2 * (size_t)dc > len) return ST_INVALID_PARAMETER;
    uint16_t pick = 0;
    for (unsigned i = 0; i < sizeof ours / sizeof ours[0] && !pick; i++)
        for (uint32_t k = 0; k < dc; k++) if (r16(b + 36 + 2 * k) == ours[i]) { pick = ours[i]; break; }
    if (!pick) return ST_NOT_SUPPORTED;
    c->csec = (uint16_t)r16(b + 4);
    c->ccaps = r32(b + 8);
    memcpy(c->cguid, b + 12, 16);
    c->ncdial = 0;
    for (uint32_t k = 0; k < dc && c->ncdial < 16; k++) c->cdial[c->ncdial++] = (uint16_t)r16(b + 36 + 2 * k);
    c->dialect = pick;
    c->negotiated = 1;
    *ol = neg_body(c, o, pick, pick == 0x0311);
    return ST_OK;
}
static uint32_t do_session(struct conn *c, uint64_t *sid, const uint8_t *h, const uint8_t *b, size_t len, uint8_t *o, size_t *ol)
{
    if (!c->negotiated) return ST_ACCESS_DENIED;
    if (len < 24 || r16(b) != 25) return ST_INVALID_PARAMETER;
    if (b[2] & 1) return ST_REQUEST_NOT_ACCEPTED;                   /* binding to another channel: no multichannel here */
    size_t so = r16(b + 12), sl = r16(b + 14);
    if (sl && (so < 64 + 24 || so + sl > 64 + len)) return ST_INVALID_PARAMETER;
    struct sess *s = 0;
    if (*sid) {
        if (!(s = sess_find(c, *sid))) return ST_USER_SESSION_DELETED;
    } else {
        for (int i = 0; i < SMBD_SESSIONS && !s; i++) if (!c->s[i].id) s = &c->s[i];
        if (!s) return ST_INSUFF_RESOURCES;
        memset(s, 0, sizeof *s);
        do rnd(&s->id, 8); while (!s->id || s->id == ~0ull || sess_find(c, s->id) != s);
        s->state = 1;
        rnd(s->ch, 8);
        *sid = s->id;
    }
    size_t tl = 0;
    int r = smbd_auth_step(h + so, sl, o + 8, SMBD_MAXTRANS, &tl, &s->spnego, &s->anon, s->ch);
    memset(o, 0, 8);
    w16(o, 9);
    w16(o + 4, 64 + 8);
    w16(o + 6, (uint32_t)tl);
    *ol = 8 + (tl ? tl : 1);
    if (tl == 0) o[8] = 0;
    if (r > 0) return ST_MORE_PROCESSING;
    if (r < 0) {
        int was = s->state;
        if (was == 2) { s->state = 2; return ST_LOGON_FAILURE; }    /* a failed new sign-in leaves a signed-in session as it was */
        memset(s, 0, sizeof *s);
        return ST_LOGON_FAILURE;
    }
    w16(o + 2, s->anon ? 2 : 1);                                    /* SMB2_SESSION_FLAG_IS_NULL / IS_GUEST: no signing is asked of anybody */
    if (s->state != 2) {
        s->state = 2;
        c->signed_in = 1;
        CNT_ADD(smbd_cnt.sessions, 1);
        CNT_ADD(smbd_cnt.total_sessions, 1);
        klog(KLOG_INFO, "smbd: %s session (dialect %x), %u at once", s->anon ? "an anonymous" : "a guest", c->dialect, smbd_cnt.sessions);
    }
    return ST_OK;
}
static uint32_t do_tree(struct conn *c, uint64_t sid, uint32_t *tid, const uint8_t *h, const uint8_t *b, size_t len, uint8_t *o, size_t *ol)
{
    char name[600];
    if (len < 8 || r16(b) != 9) return ST_INVALID_PARAMETER;
    size_t po = r16(b + 4), pl = r16(b + 6);
    if (po < 64 + 8 || po + pl > 64 + len || pl > 1000) return ST_INVALID_PARAMETER;
    size_t n = 0;                                                   /* \\server\share: the part after the last '\' */
    for (size_t i = 0; i + 1 < pl && n + 4 < sizeof name; i += 2) {
        uint32_t u = r16(h + po + i);
        if (u == '\\') { n = 0; continue; }
        char e[4];
        int k = utf8_encode(u, e);
        if (k <= 0) return ST_BAD_NETWORK_NAME;
        memcpy(name + n, e, (size_t)k);
        n += (size_t)k;
    }
    name[n] = 0;
    int share = -2;
    if (!strcasecmp(name, "IPC$")) share = -1;
    for (int i = 0; i < c->cfg->nsh && share == -2; i++) if (!strcasecmp(name, c->cfg->sh[i].name)) share = i;
    if (share == -2 || (share >= 0 && !c->cfg->sh[share].ready)) return ST_BAD_NETWORK_NAME;
    if (share >= 0 && c->cfg->sh[share].nallow && !smbd_allowed(c->cfg->sh[share].allow, c->cfg->sh[share].nallow, c->ip)) {
        CNT_ADD(smbd_cnt.refused, 1);
        return ST_ACCESS_DENIED;
    }
    struct tree *t = 0;
    for (int i = 0; i < SMBD_TREES && !t; i++) if (!c->t[i].id) t = &c->t[i];
    if (!t) return ST_INSUFF_RESOURCES;
    t->id = ++c->next_tid;
    t->sid = sid;
    t->share = share;
    *tid = t->id;
    if (share >= 0) CNT_ADD(c->cfg->sh[share].trees, 1);
    memset(o, 0, 16);
    w16(o, 16);
    o[2] = share >= 0 ? 1 : 2;                                      /* a disk, or IPC$'s pipes (of which there are none) */
    w32(o + 4, 0);                                                  /* manual caching */
    w32(o + 12, READ_GRANTED);
    *ol = 16;
    return ST_OK;
}
static uint32_t do_create(struct conn *c, struct tree *t, uint64_t sid, const uint8_t *h, const uint8_t *b, size_t len, uint8_t *o, size_t *ol)
{
    if (len < 56 || r16(b) != 57) return ST_INVALID_PARAMETER;
    if (t->share < 0) return ST_OBJECT_NAME_NOT_FOUND;              /* IPC$: no pipes are served */
    struct share *sh = &c->cfg->sh[t->share];
    uint32_t access = r32(b + 24), disp = r32(b + 36), opts = r32(b + 40);
    size_t no = r16(b + 44), nl = r16(b + 46);
    if (nl && (no < 64 + 56 || no + nl > 64 + len)) return ST_INVALID_PARAMETER;
    if ((access & WRITE_ACCESS) || (opts & 0x1000) || (disp != 1 && disp != 3)) { CNT_ADD(smbd_cnt.denied, 1); return ST_ACCESS_DENIED; }
    char *rel = kmalloc(2 * VFS_PATH_MAX), *real = rel ? rel + VFS_PATH_MAX : 0;
    if (!rel) return ST_INSUFF_RESOURCES;
    uint32_t st = smbd_path_utf8(h + no, nl, rel, VFS_PATH_MAX);
    if (!st) st = smbd_resolve(sh, rel, real);
    if (st == ST_ACCESS_DENIED) CNT_ADD(smbd_cnt.denied, 1);
    if (st == ST_OBJECT_NAME_NOT_FOUND && disp == 3) { CNT_ADD(smbd_cnt.denied, 1); st = ST_ACCESS_DENIED; }    /* OPEN_IF would make it */
    struct fsinfo fi;
    int fd = -1;
    if (!st) {
        int e = smbd_stat_path(real, &fi);                          /* a fifo or a device is never opened (an open of a fifo would wait) */
        if (e) st = e == -EPERM ? ST_ACCESS_DENIED : smbd_status_of(e);
        else if ((opts & 1) && !fi.dir) st = ST_NOT_A_DIRECTORY;
        else if ((opts & 0x40) && fi.dir) st = ST_FILE_IS_A_DIRECTORY;
    }
    if (!st) {
        long r = dv_syscall(NR_open, (long)real, O_RDONLY_ | O_NOFOLLOW_ | O_CLOEXEC_ | DV_O_NONBLOCK | (fi.dir ? O_DIRECTORY_ : 0), 0, 0, 0, 0);
        if (r < 0) st = r == -ELOOP ? ST_ACCESS_DENIED : smbd_status_of(r);
        else if (smbd_stat_fd((int)r, &fi)) { dv_close((int)r); st = ST_ACCESS_DENIED; }
        else fd = (int)r;
    }
    struct ofile *f = 0;
    int idx = -1;
    if (!st) {
        for (int i = 0; i < SMBD_FILES && idx < 0; i++) if (!c->f[i].used) idx = i;
        if (idx < 0) { dv_close(fd); st = ST_TOO_MANY_OPENED; }
    }
    if (st) { kmfree(rel); return st; }
    f = &c->f[idx];
    memset(f, 0, sizeof *f);
    f->used = 1;
    f->fd = fd;
    f->gen = ++c->fgen ? c->fgen : ++c->fgen;
    f->tid = t->id;
    f->sid = sid;
    f->share = t->share;
    f->dir = fi.dir;
    f->real = kstrdup(real);
    f->rel = kstrdup(rel);
    kmfree(rel);
    if (!f->real || !f->rel) { file_close(c, f); return ST_INSUFF_RESOURCES; }
    CNT_ADD(sh->opens, 1);
    memset(o, 0, 89);
    w16(o, 89);
    w32(o + 4, 1);                                                  /* FILE_OPENED; no oplock */
    put_times(o + 8, &fi);
    w64(o + 40, fi.alloc);
    w64(o + 48, fi.size);
    w32(o + 56, fi.attrs);
    w64(o + 64, (uint64_t)idx);
    w64(o + 72, f->gen);
    *ol = 89;
    c->last_p = (uint64_t)idx;
    c->last_v = f->gen;
    return ST_OK;
}
static uint32_t do_close(struct conn *c, struct ofile *f, const uint8_t *b, size_t len, uint8_t *o, size_t *ol)
{
    if (len < 24 || r16(b) != 24) return ST_INVALID_PARAMETER;
    memset(o, 0, 60);
    w16(o, 60);
    struct fsinfo fi;
    if ((r16(b + 2) & 1) && !smbd_stat_fd(f->fd, &fi)) {
        w16(o + 2, 1);
        put_times(o + 8, &fi);
        w64(o + 40, fi.alloc);
        w64(o + 48, fi.size);
        w32(o + 56, fi.attrs);
    }
    file_close(c, f);
    *ol = 60;
    return ST_OK;
}
static uint32_t do_read(struct conn *c, struct ofile *f, const uint8_t *b, size_t len, uint8_t *o, size_t room, size_t *ol)
{
    if (len < 48 || r16(b) != 49) return ST_INVALID_PARAMETER;
    if (f->dir) return ST_INVALID_DEVICE_REQ;
    uint32_t want = r32(b + 4), minc = r32(b + 32);
    uint64_t off = r64(b + 8);
    if (want > SMBD_MAXREAD) return ST_INVALID_PARAMETER;
    if (room < 16 + 8) return ST_INSUFF_RESOURCES;
    if (want > room - 16) want = (uint32_t)(room - 16);             /* a READ inside a compound: what still fits */
    if (c->sf_ok) {                                                 /* alone in its frame: the kernel sends the file's bytes itself */
        struct fsinfo fi;
        int e = smbd_stat_fd(f->fd, &fi);
        if (e) return smbd_status_of(e);
        if (off >= fi.size) return ST_END_OF_FILE;
        uint64_t got = fi.size - off < want ? fi.size - off : want;
        if (got < minc) return ST_END_OF_FILE;
        memset(o, 0, 16);
        w16(o, 17);
        o[2] = 64 + 16;
        w32(o + 4, (uint32_t)got);
        *ol = 16;
        c->sf_fd = f->fd;
        c->sf_off = off;
        c->sf_len = got;
        c->bytes += got;
        CNT_ADD(smbd_cnt.bytes, got);
        CNT_ADD(c->cfg->sh[f->share].bytes, got);
        return ST_OK;
    }
    uint8_t *d = o + 16;                                            /* the data straight into the answer that goes out */
    size_t got = 0;
    while (got < want) {
        long k = dv_syscall(NR_pread64, f->fd, (long)(d + got), (long)(want - got), (long)(off + got), 0, 0);
        if (k == -EINTR || k == -EAGAIN) continue;
        if (k < 0) { if (!got) return smbd_status_of(k); break; }
        if (!k) break;
        got += (size_t)k;
    }
    if (!got && want) return ST_END_OF_FILE;
    if (got < minc) return ST_END_OF_FILE;
    memset(o, 0, 16);
    w16(o, 17);
    o[2] = 64 + 16;
    w32(o + 4, (uint32_t)got);
    *ol = 16 + got;
    c->bytes += got;
    CNT_ADD(smbd_cnt.bytes, got);
    CNT_ADD(c->cfg->sh[f->share].bytes, got);
    return ST_OK;
}
static size_t dir_entry(uint8_t *e, size_t room, int cls, const char *name, const struct fsinfo *fi)
{
    uint8_t nm[1024];
    size_t nl = smbd_utf16(nm, sizeof nm, name), fix;
    if (!nl) return 0;
    switch (cls) {
    case 1: fix = 64; break;                                        /* FileDirectoryInformation */
    case 2: fix = 68; break;                                        /* FileFullDirectoryInformation */
    case 3: fix = 94; break;                                        /* FileBothDirectoryInformation */
    case 12: fix = 12; break;                                       /* FileNamesInformation */
    case 37: fix = 104; break;                                      /* FileIdBothDirectoryInformation */
    case 38: fix = 80; break;                                       /* FileIdFullDirectoryInformation */
    default: return 0;
    }
    if (fix + nl > room) return (size_t)-1;
    memset(e, 0, fix);
    if (cls == 12) { w32(e + 8, (uint32_t)nl); memcpy(e + 12, nm, nl); return fix + nl; }
    put_times(e + 8, fi);
    w64(e + 40, fi->size);
    w64(e + 48, fi->alloc);
    w32(e + 56, fi->attrs);
    w32(e + 60, (uint32_t)nl);
    if (cls == 37) w64(e + 96, fi->ino);
    if (cls == 38) w64(e + 72, fi->ino);
    memcpy(e + fix, nm, nl);
    return fix + nl;
}
static uint32_t do_querydir(struct conn *c, struct ofile *f, const uint8_t *h, const uint8_t *b, size_t len, uint8_t *o, size_t room, size_t *ol)
{
    if (len < 32 || r16(b) != 33) return ST_INVALID_PARAMETER;
    int cls = b[2], fl = b[3];
    if (cls != 1 && cls != 2 && cls != 3 && cls != 12 && cls != 37 && cls != 38) return ST_INVALID_INFO_CLASS;
    if (!f->dir) return ST_INVALID_PARAMETER;
    size_t no = r16(b + 24), nl = r16(b + 26), out = r32(b + 28);
    if (nl && (no < 64 + 32 || no + nl > 64 + len)) return ST_INVALID_PARAMETER;
    int first = 0;
    if (!f->listed || (fl & 0x11)) {                                /* the first, RESTART_SCANS, REOPEN: the folder is read again */
        if (nl) {
            char *p = kmalloc(nl * 2 + 4);
            if (!p) return ST_INSUFF_RESOURCES;
            size_t n = 0;
            for (size_t i = 0; i + 1 < nl; i += 2) { char e[4]; int k = utf8_encode(r16(h + no + i), e); if (k > 0) { memcpy(p + n, e, (size_t)k); n += (size_t)k; } }
            p[n] = 0;
            kmfree(f->pat);
            f->pat = p;
        }
        long d = dv_syscall(NR_open, (long)f->real, O_RDONLY_ | O_DIRECTORY_ | O_NOFOLLOW_ | O_CLOEXEC_, 0, 0, 0, 0);
        if (d < 0) return smbd_status_of(d);
        int r = smbd_dir_read((int)d, &f->dl);
        dv_close((int)d);
        if (r) return smbd_status_of(r);
        f->dl.pos = 0;
        f->listed = 1;
        first = 1;
    }
    const char *pat = f->pat && *f->pat ? f->pat : "*";
    if (out > SMBD_MAXTRANS) out = SMBD_MAXTRANS;
    if (room < 8) return ST_INSUFF_RESOURCES;
    if (out > room - 8) out = room - 8;
    uint8_t *data = o + 8;
    size_t at = 0, last = (size_t)-1;
    uint32_t k = 0;
    while (f->dl.pos < f->dl.n) {
        const char *name = f->dl.buf + f->dl.off[f->dl.pos];
        struct fsinfo e;
        if (!smbd_match(pat, name) || smbd_dir_entry(&c->cfg->sh[f->share], f->real, name, &e)) { f->dl.pos++; continue; }
        size_t start = (at + 7) & ~(size_t)7;
        if (start > out) break;
        size_t n = dir_entry(data + start, out - start, cls, name, &e);
        if (n == (size_t)-1) { if (!k) return ST_INFO_LENGTH_MISMATCH; break; }
        f->dl.pos++;
        if (!n) continue;                                           /* a name that is not UTF-8: left out */
        if (last != (size_t)-1) w32(data + last, (uint32_t)(start - last));
        memset(data + at, 0, start - at);
        last = start;
        at = start + n;
        k++;
        if (fl & 0x2) break;                                        /* RETURN_SINGLE_ENTRY */
    }
    if (!k) return first ? ST_NO_SUCH_FILE : ST_NO_MORE_FILES;
    memset(o, 0, 8);
    w16(o, 9);
    w16(o + 2, 64 + 8);
    w32(o + 4, (uint32_t)at);
    *ol = 8 + at;
    return ST_OK;
}
/* one FILE_* information class into p (room bytes): the length, 0 for a class not served, (size_t)-1 when it does not fit */
static size_t file_info(struct ofile *f, int cls, uint8_t *p, size_t room, const struct fsinfo *fi, int *partial)
{
    uint8_t name[2048];
    size_t nl = 0, need;
    *partial = 0;
    switch (cls) {
    case 4: need = 40; break;                                       /* Basic */
    case 5: need = 24; break;                                       /* Standard */
    case 6: need = 8; break;                                        /* Internal */
    case 7: case 8: case 16: case 17: need = 4; break;              /* Ea, Access, Mode, Alignment */
    case 14: need = 8; break;                                       /* Position */
    case 18: case 9: case 48:                                       /* All, Name, NormalizedName: "\" and the path in the share */
        name[0] = '\\'; name[1] = 0; nl = 2;
        if (*f->rel) { size_t k = smbd_utf16(name + 2, sizeof name - 2, f->rel); for (size_t i = 2; i < 2 + k; i += 2) if (name[i] == '/' && !name[i + 1]) name[i] = '\\'; nl += k; }
        need = (cls == 18 ? 100 : 4) + nl;
        break;
    case 21: {                                                      /* AlternateName: no 8.3 names here, so the name's last part */
        const char *last = strrchr(f->rel, '/');
        last = last ? last + 1 : f->rel;
        nl = *last ? smbd_utf16(name, sizeof name, last) : 0;
        if (!nl) { name[0] = '\\'; name[1] = 0; nl = 2; }
        need = 4 + nl;
        break;
    }
    case 22: need = fi->dir ? 0 : 24 + 14; break;                   /* Stream: "::$DATA" for a file, nothing for a folder */
    case 28: need = 16; break;                                      /* Compression */
    case 34: need = 56; break;                                      /* NetworkOpen */
    case 35: need = 8; break;                                       /* AttributeTag */
    default: return 0;
    }
    if (need > room) {
        if (cls != 18 && cls != 9 && cls != 48 && cls != 21) return (size_t)-1;
        if (room < (cls == 18 ? 104u : 8u)) return (size_t)-1;
        *partial = 1;
        nl = (room - (cls == 18 ? 100 : 4)) & ~(size_t)1;
        need = room;
    }
    memset(p, 0, need);
    switch (cls) {
    case 4: put_times(p, fi); w32(p + 32, fi->attrs); break;
    case 5: w64(p, fi->alloc); w64(p + 8, fi->size); w32(p + 16, (uint32_t)fi->nlink); p[21] = (uint8_t)fi->dir; break;
    case 6: w64(p, fi->ino); break;
    case 8: w32(p, READ_GRANTED); break;
    case 9: case 21: case 48: w32(p, (uint32_t)nl); memcpy(p + 4, name, nl); break;
    case 18:
        put_times(p, fi); w32(p + 32, fi->attrs);
        w64(p + 40, fi->alloc); w64(p + 48, fi->size); w32(p + 56, (uint32_t)fi->nlink); p[61] = (uint8_t)fi->dir;
        w64(p + 64, fi->ino);
        w32(p + 76, READ_GRANTED);
        w32(p + 96, (uint32_t)nl); memcpy(p + 100, name, nl);
        break;
    case 22:
        if (!fi->dir) { w32(p + 4, 14); w64(p + 8, fi->size); w64(p + 16, fi->alloc); smbd_utf16(p + 24, 14, "::$DATA"); }
        break;
    case 28: w64(p, fi->size); break;
    case 34: put_times(p, fi); w64(p + 32, fi->alloc); w64(p + 40, fi->size); w32(p + 48, fi->attrs); break;
    case 35: w32(p, fi->attrs); break;
    }
    return need;
}
static size_t fs_info(struct conn *c, struct ofile *f, int cls, uint8_t *p, size_t room, int *partial)
{
    struct lstatfs_ s;
    const struct share *sh = &c->cfg->sh[f->share];
    *partial = 0;
    memset(&s, 0, sizeof s);
    if ((cls == 3 || cls == 7) && dv_syscall(NR_statfs, (long)f->real, (long)&s, 0, 0, 0, 0)) memset(&s, 0, sizeof s);
    uint64_t bs = s.frsize ? (uint64_t)s.frsize : s.bsize ? (uint64_t)s.bsize : 4096;
    uint32_t spu = bs >= 512 ? (uint32_t)(bs / 512) : 1;
    size_t need;
    switch (cls) {
    case 1: need = 18 + 2 * strlen(sh->name); break;               /* Volume: the share's name as the label */
    case 3: need = 24; break;                                       /* Size */
    case 4: need = 8; break;                                        /* Device */
    case 5: need = 12 + 8; break;                                   /* Attribute: "NTFS" */
    case 7: need = 32; break;                                       /* FullSize */
    case 11: need = 28; break;                                      /* SectorSize */
    default: return 0;
    }
    if (need > room) { if (cls != 1 && cls != 5) return (size_t)-1; *partial = 1; need = room & ~(size_t)1; if (need < (cls == 1 ? 18u : 12u)) return (size_t)-1; }
    memset(p, 0, need);
    switch (cls) {
    case 1: {
        uint8_t lab[200];
        size_t ll = smbd_utf16(lab, sizeof lab, sh->name);
        if (ll > need - 18) ll = need - 18;
        w32(p + 8, sh->serial); w32(p + 12, (uint32_t)ll); memcpy(p + 18, lab, ll);
        break;
    }
    case 3: w64(p, (uint64_t)s.blocks); w64(p + 8, (uint64_t)s.bavail); w32(p + 16, spu); w32(p + 20, 512); break;
    case 4: w32(p, 7); w32(p + 4, 0x20 | 0x2); break;              /* FILE_DEVICE_DISK; mounted, read only */
    case 5: {
        w32(p, 0x1 | 0x2 | 0x4 | 0x80000);                         /* case-sensitive search, case kept, Unicode, a read-only volume */
        w32(p + 4, 255);
        uint8_t nm[8];
        smbd_utf16(nm, 8, "NTFS");
        size_t k = need - 12 < 8 ? need - 12 : 8;
        w32(p + 8, (uint32_t)k); memcpy(p + 12, nm, k);
        break;
    }
    case 7: w64(p, (uint64_t)s.blocks); w64(p + 8, (uint64_t)s.bavail); w64(p + 16, (uint64_t)s.bavail); w32(p + 24, spu); w32(p + 28, 512); break;
    case 11: w32(p, 512); w32(p + 4, 512); w32(p + 8, 4096); w32(p + 12, 512); w32(p + 16, 0x3); break;
    }
    return need;
}
/* a security descriptor (self-relative): owner and group Everyone, a DACL with one ACE: Everyone may read (what AdditionalInformation asks of
 * owner 1, group 2, DACL 4; a SACL is never given).  Windows' Properties and smbclient's allinfo ask for it.  Its length */
static size_t sec_desc(uint8_t *p, uint32_t want, int dir)
{
    static const uint8_t everyone[12] = { 1, 1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0 };   /* S-1-1-0 */
    size_t n = 20;
    memset(p, 0, 20);
    p[0] = 1;
    w16(p + 2, 0x8000 | ((want & 4) ? 0x4 : 0));                    /* self-relative, DACL present */
    if (want & 1) { w32(p + 4, (uint32_t)n); memcpy(p + n, everyone, 12); n += 12; }
    if (want & 2) { w32(p + 8, (uint32_t)n); memcpy(p + n, everyone, 12); n += 12; }
    if (want & 4) {
        w32(p + 16, (uint32_t)n);
        uint8_t *a = p + n;
        a[0] = 2; a[1] = 0; w16(a + 2, 8 + 20); w16(a + 4, 1); w16(a + 6, 0);
        a[8] = 0; a[9] = dir ? 0x3 : 0; w16(a + 10, 20); w32(a + 12, READ_GRANTED | 0x20);   /* allowed; inherited by files and folders */
        memcpy(a + 16, everyone, 12);
        n += 8 + 20;
    }
    return n;
}
static uint32_t do_queryinfo(struct conn *c, struct ofile *f, const uint8_t *b, size_t len, uint8_t *o, size_t room, size_t *ol)
{
    if (len < 40 || r16(b) != 41) return ST_INVALID_PARAMETER;
    int type = b[2], cls = b[3], partial = 0;
    size_t out = r32(b + 4), n;
    if (room < 8) return ST_INSUFF_RESOURCES;
    if (out > room - 8) out = room - 8;
    if (out > SMBD_MAXTRANS) out = SMBD_MAXTRANS;
    if (type == 1) {
        struct fsinfo fi;
        int e = smbd_stat_fd(f->fd, &fi);
        if (e) return smbd_status_of(e);
        n = file_info(f, cls, o + 8, out, &fi, &partial);
    } else if (type == 2) n = fs_info(c, f, cls, o + 8, out, &partial);
    else if (type == 3) {
        uint8_t sd[128];
        n = sec_desc(sd, r32(b + 16), f->dir);
        if (n > out) {                                              /* too small: STATUS_BUFFER_TOO_SMALL with the size it needs */
            memset(o, 0, 12); w16(o, 9); w32(o + 4, 4); w32(o + 8, (uint32_t)n);
            *ol = 12;
            return 0xC0000023u;
        }
        memcpy(o + 8, sd, n);
    } else return ST_NOT_SUPPORTED;                                 /* quotas */
    if (!n && !(type == 1 && cls == 22)) return ST_INVALID_INFO_CLASS;
    if (n == (size_t)-1) return ST_INFO_LENGTH_MISMATCH;
    memset(o, 0, 8);
    w16(o, 9);
    w16(o + 2, 64 + 8);
    w32(o + 4, (uint32_t)n);
    *ol = 8 + (n ? n : 1);
    if (!n) o[8] = 0;
    return partial ? ST_BUFFER_OVERFLOW : ST_OK;
}
static uint32_t do_ioctl(struct conn *c, const uint8_t *h, const uint8_t *b, size_t len, uint8_t *o, size_t *ol, int *drop)
{
    if (len < 56 || r16(b) != 57) return ST_INVALID_PARAMETER;
    uint32_t ctl = r32(b + 4), io = r32(b + 24), ic = r32(b + 28);
    if (ic && (io < 64 + 56 || (size_t)io + ic > 64 + len)) return ST_INVALID_PARAMETER;
    if (ctl == 0x00140204u) {                                       /* FSCTL_VALIDATE_NEGOTIATE_INFO (3.0, 3.0.2) */
        const uint8_t *in = h + io;
        if (c->dialect == 0x0311 || ic < 24) { *drop = 1; return ST_ACCESS_DENIED; }
        uint32_t dc = r16(in + 22);
        int same = r32(in) == c->ccaps && !memcmp(in + 4, c->cguid, 16) && r16(in + 20) == c->csec && (int)dc == c->ncdial && 24 + 2 * (size_t)dc <= ic;
        for (uint32_t i = 0; same && i < dc; i++) same = r16(in + 24 + 2 * i) == c->cdial[i];
        if (!same) { *drop = 1; return ST_ACCESS_DENIED; }          /* someone changed the NEGOTIATE on the way: the connection goes */
        memset(o, 0, 48 + 24);
        w16(o, 49);
        w32(o + 4, ctl);
        memcpy(o + 8, b + 8, 16);
        w32(o + 24, 64 + 48);
        w32(o + 32, 64 + 48);
        w32(o + 36, 24);
        uint8_t *x = o + 48;
        w32(x, c->dialect == 0x0202 ? 0 : CAP_LARGE_MTU);
        memcpy(x + 4, server_guid, 16);
        w16(x + 20, 1);
        w16(x + 22, c->dialect);
        *ol = 48 + 24;
        return ST_OK;
    }
    if (ctl == 0x00060194u || ctl == 0x000601B0u) return ST_FS_DRIVER_REQUIRED;     /* DFS referrals: no DFS here */
    if (((ctl >> 14) & 3) & 2) { CNT_ADD(smbd_cnt.denied, 1); return ST_ACCESS_DENIED; }   /* an FSCTL that writes */
    return ST_NOT_SUPPORTED;
}

/* ------------------------------------------------------------ one request of a compound */
static void one(struct conn *c, const uint8_t *h, size_t len, int *drop)
{
    uint32_t cmd = r16(h + 12), flags = r32(h + 16), charge = r16(h + 6), want = r16(h + 14), st = ST_OK;
    uint64_t sid = r64(h + 40);
    uint32_t tid = r32(h + 36);
    int related = (flags & F_RELATED) != 0;
    if (related) {
        if (sid == ~0ull) sid = c->last_sid;
        if (tid == ~0u) tid = c->last_tid;
    }
    if (cmd == C_CANCEL) return;                                    /* nothing waits here, so nothing is cancelled; CANCEL has no answer */
    /* where the answer goes: after the one before, 8-aligned, with NextCommand pointing at it */
    size_t at = c->olen;
    if (c->prev != (size_t)-1) {
        while (at & 7) c->out[4 + at++] = 0;
        w32(c->out + 4 + c->prev + 20, (uint32_t)(at - c->prev));
    }
    if (at + 64 + 4096 > SMBD_OUTBUF - 4) { *drop = 1; return; }  /* a compound whose answers do not fit: the connection goes */
    uint8_t *rh = c->out + 4 + at, *o = rh + 64;
    size_t room = SMBD_OUTBUF - 4 - at - 64 - 8, ol = 0;
    const uint8_t *b = h + 64;
    size_t bl = len - 64;
    if (c->truncated && cmd != C_WRITE) st = ST_INVALID_PARAMETER;
    else if (related && (c->last_status & 0xC0000000u) == 0xC0000000u) st = c->last_status;   /* the one before failed: so does this */
    else if (cmd == C_NEGOTIATE) { st = do_negotiate(c, b, bl, o, &ol); if (st) *drop = 1; }
    else if (cmd == C_SESSION_SETUP) st = do_session(c, &sid, h, b, bl, o, &ol);
    else if (cmd == C_ECHO) { memset(o, 0, 4); w16(o, 4); ol = 4; }
    else {
        struct sess *s = sess_find(c, sid);
        struct tree *t = 0;
        if (!s || s->state != 2) st = ST_USER_SESSION_DELETED;
        else if (cmd == C_LOGOFF) { sess_drop(c, s); memset(o, 0, 4); w16(o, 4); ol = 4; }
        else if (cmd == C_TREE_CONNECT) st = do_tree(c, sid, &tid, h, b, bl, o, &ol);
        else if (!(t = tree_find(c, tid, sid))) st = ST_NETWORK_NAME_DELETED;
        else if (cmd == C_TREE_DISCONNECT) { tree_drop(c, t); memset(o, 0, 4); w16(o, 4); ol = 4; }
        else if (cmd == C_CREATE) st = do_create(c, t, sid, h, b, bl, o, &ol);
        else if (cmd == C_IOCTL) st = do_ioctl(c, h, b, bl, o, &ol, drop);
        else if (cmd == C_WRITE || cmd == C_SET_INFO || cmd == C_FLUSH) { CNT_ADD(smbd_cnt.denied, 1); st = ST_ACCESS_DENIED; }
        else if (cmd == C_CLOSE || cmd == C_READ || cmd == C_QUERY_DIRECTORY || cmd == C_QUERY_INFO) {
            const uint8_t *fid = cmd == C_CLOSE ? b + 8 : cmd == C_READ ? b + 16 : cmd == C_QUERY_DIRECTORY ? b + 8 : b + 24;
            struct ofile *f = bl >= (size_t)(fid - b) + 16 ? file_get(c, fid, sid, tid, related) : 0;
            if (!f) st = ST_FILE_CLOSED;
            else if (cmd == C_CLOSE) st = do_close(c, f, b, bl, o, &ol);
            else if (cmd == C_READ) st = do_read(c, f, b, bl, o, room, &ol);
            else if (cmd == C_QUERY_DIRECTORY) st = do_querydir(c, f, h, b, bl, o, room, &ol);
            else st = do_queryinfo(c, f, b, bl, o, room, &ol);
            if (f && cmd != C_CLOSE && !st) { c->last_p = (uint64_t)(f - c->f); c->last_v = f->gen; }
        } else st = ST_NOT_SUPPORTED;                               /* LOCK, CHANGE_NOTIFY, OPLOCK_BREAK and whatever comes */
    }
    /* an error's body; MORE_PROCESSING and BUFFER_OVERFLOW keep theirs */
    if (st && st != ST_MORE_PROCESSING && st != ST_BUFFER_OVERFLOW && st != 0xC0000023u) { memset(o, 0, 9); w16(o, 9); ol = 9; }
    /* credits: what was asked, as long as no more than CREDIT_CAP are out; never none at all */
    uint32_t used = c->dialect == 0x0202 || !charge ? 1 : charge;
    c->credits = c->credits > used ? c->credits - used : 0;
    uint32_t g = want ? want : 1;
    if (c->credits + g > CREDIT_CAP) g = CREDIT_CAP > c->credits ? CREDIT_CAP - c->credits : 0;
    if (!c->credits && !g) g = 1;
    c->credits += g;
    memset(rh, 0, 64);
    memcpy(rh, h, 4);
    w16(rh + 4, 64);
    w16(rh + 6, charge);
    w32(rh + 8, st);
    w16(rh + 12, cmd);
    w16(rh + 14, g);
    w32(rh + 16, F_RESPONSE | (flags & F_RELATED));
    memcpy(rh + 24, h + 24, 8);                                     /* MessageId */
    memcpy(rh + 32, h + 32, 4);
    w32(rh + 36, tid);
    w64(rh + 40, sid);
    c->prev = at;
    c->olen = at + 64 + ol;
    c->last_sid = sid;
    c->last_tid = tid;
    c->last_status = st;
}
/* SMB1's NEGOTIATE (Windows and old clients start with it): straight on to SMB2 with dialect 2.?? (or 2.0.2 when that is all) */
static int smb1_negotiate(struct conn *c)
{
    const uint8_t *m = c->in;
    if (c->inlen < 35 || m[4] != 0x72 || c->negotiated) return -1;
    int any = 0, two = 0;
    for (size_t i = 35; i + 9 <= c->inlen; i++) {
        if (!memcmp(m + i, "SMB 2.???", 9)) any = 1;
        if (!memcmp(m + i, "SMB 2.002", 9)) two = 1;
    }
    if (!any && !two) return -1;
    uint8_t *rh = c->out + 4;
    memset(rh, 0, 64);
    rh[0] = 0xFE; rh[1] = 'S'; rh[2] = 'M'; rh[3] = 'B';
    w16(rh + 4, 64);
    w16(rh + 14, 1);
    w32(rh + 16, F_RESPONSE);
    size_t ol = neg_body(c, rh + 64, any ? 0x02FF : 0x0202, 0);
    if (!any) { c->dialect = 0x0202; c->negotiated = 1; }
    c->credits = 1;
    c->olen = 64 + ol;
    return 0;
}
static int frame(struct conn *c)
{
    uint8_t nb[4];
    for (;;) {
        if (wait_in(c->fd, SMBD_IDLE_MS) || recv_all(c->fd, nb, 4)) return -1;
        if (nb[0] == 0x85) continue;                                /* a NetBIOS keep-alive */
        if (nb[0]) return -1;
        break;
    }
    size_t l = (size_t)nb[1] << 16 | (size_t)nb[2] << 8 | nb[3];
    if (l < 4) return -1;
    c->truncated = l > SMBD_INBUF;
    c->inlen = c->truncated ? SMBD_INBUF : l;
    if (recv_all(c->fd, c->in, c->inlen)) return -1;
    for (size_t left = l - c->inlen; left;) {                       /* a WRITE's data or the like: read past it */
        size_t k = left < 65536 ? left : 65536;
        if (recv_all(c->fd, c->out, k)) return -1;
        left -= k;
    }
    return 0;
}
static int request(struct conn *c)
{
    int drop = 0;
    c->olen = 0;
    c->prev = (size_t)-1;
    c->last_status = 0;
    c->sf_len = 0;
    c->sf_ok = 0;
    const uint8_t *m = c->in;
    if (c->inlen >= 4 && m[0] == 0xFF && m[1] == 'S' && m[2] == 'M' && m[3] == 'B') {
        if (smb1_negotiate(c)) return -1;
    } else {
        size_t off = 0;
        for (;;) {
            if (off + 64 > c->inlen) return -1;
            const uint8_t *h = c->in + off;
            if (h[0] != 0xFE || h[1] != 'S' || h[2] != 'M' || h[3] != 'B' || r16(h + 4) != 64) return -1;   /* 0xFD: sealed; we never offered it */
            uint32_t next = r32(h + 20);
            size_t len = next ? next : c->inlen - off;
            if (next && ((next & 7) || off + next + 64 > c->inlen || next < 64)) return -1;
            c->sf_ok = !off && !next && r16(h + 12) == C_READ;
            one(c, h, len, &drop);
            if (drop || !next) break;
            off += next;
        }
    }
    if (c->olen) {
        size_t n = c->olen + c->sf_len;
        c->out[0] = 0; c->out[1] = (uint8_t)(n >> 16); c->out[2] = (uint8_t)(n >> 8); c->out[3] = (uint8_t)n;
        if (send_all(c->fd, c->out, c->olen + 4, c->sf_len ? 0x8000 : 0)) return -1;     /* MSG_MORE: the data follows */
        if (c->sf_len && send_file(c)) return -1;
    }
    return drop ? -1 : 0;
}

void smbd_proto_init(void) { rnd(server_guid, 16); }             /* once, before the first worker */

void smbd_serve_conn(int fd, uint32_t ip, struct config *cfg)
{
    struct conn *c = kzalloc(sizeof *c);
    if (c) { c->in = kmalloc(SMBD_INBUF); c->out = kmalloc(SMBD_OUTBUF); c->f = kzalloc(SMBD_FILES * sizeof *c->f); }
    if (c && c->in && c->out && c->f) {
        c->fd = fd;
        c->ip = ip;
        c->cfg = cfg;
        c->credits = 1;
        for (int i = 0; i < SMBD_FILES; i++) c->f[i].fd = -1;
        while (!frame(c) && !request(c)) { }
        for (int i = 0; i < SMBD_SESSIONS; i++) if (c->s[i].id) sess_drop(c, &c->s[i]);
        for (int i = 0; i < SMBD_FILES; i++) if (c->f[i].used) file_close(c, &c->f[i]);
        if (c->signed_in) klog(KLOG_INFO, "smbd: a connection ended (%llu MB read)", (unsigned long long)(c->bytes >> 20));
    }
    if (c) { kmfree(c->in); kmfree(c->out); kmfree(c->f); }
    kmfree(c);
}
