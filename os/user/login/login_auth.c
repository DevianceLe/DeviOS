/* login_auth.c -- the accounts' passwords: scrypt (RFC 7914), their files, the wrong tries, the sign-in settings
 * (login_auth.h, docs/accounts.md). */
#include "login_auth.h"
#include "accounts.h"
#include "klib.h"
#include "clock.h"
#include "tls.h"                 /* sha256 */
#include "vfs.h"
#include "dvsys.h"

void la_wipe(void *p, size_t n)
{
    volatile uint8_t *b = p;
    while (n--) *b++ = 0;
}

int la_equal(const uint8_t *a, const uint8_t *b, size_t n)
{
    uint8_t d = 0;
    for (size_t i = 0; i < n; i++) d |= (uint8_t)(a[i] ^ b[i]);
    return d == 0;
}

/* ------------------------------------------------------------------ PBKDF2-HMAC-SHA256, one round (all scrypt needs) */
static void pbkdf2_1(const void *pw, size_t n, const void *salt, size_t sn, uint8_t *out, size_t outn)
{
    uint8_t k[64], ipad[64], opad[64], h[32];
    struct sha256_ctx c, ci, co;
    memset(k, 0, sizeof k);
    if (n > 64) sha256(pw, n, k);
    else memcpy(k, pw, n);
    for (int i = 0; i < 64; i++) { ipad[i] = k[i] ^ 0x36; opad[i] = k[i] ^ 0x5C; }
    sha256_init(&ci);
    sha256_update(&ci, ipad, 64);
    sha256_init(&co);
    sha256_update(&co, opad, 64);
    for (uint32_t block = 1; outn; block++) {
        uint8_t be[4] = { (uint8_t)(block >> 24), (uint8_t)(block >> 16), (uint8_t)(block >> 8), (uint8_t)block };
        c = ci;
        sha256_update(&c, salt, sn);
        sha256_update(&c, be, 4);
        sha256_final(&c, h);
        c = co;
        sha256_update(&c, h, 32);
        sha256_final(&c, h);
        size_t t = outn < 32 ? outn : 32;
        memcpy(out, h, t);
        out += t;
        outn -= t;
    }
    la_wipe(k, sizeof k);
    la_wipe(ipad, sizeof ipad);
    la_wipe(opad, sizeof opad);
    la_wipe(h, sizeof h);
    la_wipe(&c, sizeof c);
    la_wipe(&ci, sizeof ci);
    la_wipe(&co, sizeof co);
}

/* ------------------------------------------------------------------ scrypt */
#define RO(a, b) (((a) << (b)) | ((a) >> (32 - (b))))
static void salsa8(uint32_t b[16])
{
    uint32_t x0 = b[0], x1 = b[1], x2 = b[2], x3 = b[3], x4 = b[4], x5 = b[5], x6 = b[6], x7 = b[7];
    uint32_t x8 = b[8], x9 = b[9], xa = b[10], xb = b[11], xc = b[12], xd = b[13], xe = b[14], xf = b[15];
#define QR(a, b, c, d) b ^= RO(a + d, 7); c ^= RO(b + a, 9); d ^= RO(c + b, 13); a ^= RO(d + c, 18)
    for (int i = 0; i < 4; i++) {
        QR(x0, x4, x8, xc); QR(x5, x9, xd, x1); QR(xa, xe, x2, x6); QR(xf, x3, x7, xb);
        QR(x0, x1, x2, x3); QR(x5, x6, x7, x4); QR(xa, xb, x8, x9); QR(xf, xc, xd, xe);
    }
#undef QR
    b[0] += x0; b[1] += x1; b[2] += x2; b[3] += x3; b[4] += x4; b[5] += x5; b[6] += x6; b[7] += x7;
    b[8] += x8; b[9] += x9; b[10] += xa; b[11] += xb; b[12] += xc; b[13] += xd; b[14] += xe; b[15] += xf;
}

/* b: 2r blocks of 64 bytes; y: room for as many */
static void blockmix(uint32_t *b, uint32_t *y, uint32_t r)
{
    uint32_t x[16];
    memcpy(x, b + (2 * r - 1) * 16, 64);
    for (uint32_t i = 0; i < 2 * r; i++) {
        const uint32_t *s = b + i * 16;
        for (int j = 0; j < 16; j++) x[j] ^= s[j];
        salsa8(x);
        memcpy(y + (i / 2 + (i & 1) * r) * 16, x, 64);
    }
    memcpy(b, y, (size_t)r * 128);
}

int la_scrypt(const void *pw, size_t n, const void *salt, size_t sn, uint32_t logn, uint32_t r, uint32_t p,
              uint8_t *out, size_t outn)
{
    size_t bl = (size_t)r * 128, words = (size_t)r * 32, N = (size_t)1 << logn;
    size_t total = bl * N + bl * p + bl;
    uint8_t *m = dv_mmap(0, total, DV_PROT_READ | DV_PROT_WRITE, DV_MAP_PRIVATE | DV_MAP_ANON, -1, 0);
    if (m == DV_MAP_FAILED || ((long)m < 0 && (long)m > -4096)) return -ENOMEM;
    uint32_t *v = (uint32_t *)(void *)m, *b = (uint32_t *)(void *)(m + bl * N), *y = (uint32_t *)(void *)(m + bl * N + bl * p);
    pbkdf2_1(pw, n, salt, sn, (uint8_t *)b, bl * p);
    for (uint32_t k = 0; k < p; k++) {
        uint32_t *x = b + words * k;
        for (size_t i = 0; i < N; i++) { memcpy(v + i * words, x, bl); blockmix(x, y, r); }
        for (size_t i = 0; i < N; i++) {
            uint64_t *d = (uint64_t *)(void *)x;
            const uint64_t *s = (const uint64_t *)(const void *)(v + (x[(2 * r - 1) * 16] & (N - 1)) * words);
            for (size_t j = 0; j < words / 2; j++) d[j] ^= s[j];
            blockmix(x, y, r);
        }
    }
    pbkdf2_1(pw, n, b, bl * p, out, outn);
    memset(m, 0, total);
    __asm__ volatile("" ::: "memory");
    dv_munmap(m, total);
    return 0;
}

int la_hash(const void *pw, size_t n, const struct la_rec *rec, uint8_t out[32])
{
    return la_scrypt(pw, n, rec->salt, sizeof rec->salt, rec->logn, rec->r, rec->p, out, 32);
}

/* ------------------------------------------------------------------ files */
#define NR_FSYNC 74
static int dir_sync(const char *path)
{
    char d[128];
    strlcpy(d, path, sizeof d);
    char *s = strrchr(d, '/');
    if (!s || s == d) return 0;
    *s = 0;
    int fd = dv_open(d, DV_O_CLOEXEC, 0);
    if (fd < 0) return fd;
    long r = dv_syscall(NR_FSYNC, fd, 0, 0, 0, 0, 0);
    dv_close(fd);
    return (int)r;
}

/* the whole file or the old one, on the disk when this returns */
static int put_file(const char *path, const void *data, size_t n, int mode)
{
    char tmp[128];
    ksnprintf(tmp, sizeof tmp, "%s.new", path);
    dv_unlink(tmp);
    int fd = dv_open(tmp, DV_O_WRONLY | DV_O_CREAT | DV_O_TRUNC | DV_O_CLOEXEC, mode);
    if (fd < 0) return fd;
    long r = n ? dv_write(fd, data, n) : 0;
    int rc = r == (long)n ? 0 : r < 0 ? (int)r : -EIO;
    if (!rc) rc = (int)dv_syscall(NR_FSYNC, fd, 0, 0, 0, 0, 0);
    dv_close(fd);
    if (!rc) rc = dv_rename(tmp, path);
    if (rc) dv_unlink(tmp);
    else dir_sync(path);
    return rc;
}

/* the file's bytes: their number (cap: too long), or -errno */
static int get_file(const char *path, char *b, int cap)
{
    int fd = dv_open(path, DV_O_CLOEXEC, 0), n = 0;
    if (fd < 0) return fd;
    while (n < cap) {
        long r = dv_read(fd, b + n, (size_t)(cap - n));
        if (r == -4) continue;
        if (r < 0) { dv_close(fd); return (int)r; }
        if (!r) break;
        n += (int)r;
    }
    dv_close(fd);
    return n;
}

static int drop(const char *path)
{
    int r = dv_unlink(path);
    if (r == -ENOENT) return 0;
    if (!r) dir_sync(path);
    return r;
}

static int la_dir(void)
{
    vfs_mkdir_p("/var/lib", 0755);
    int r = dv_mkdir(LA_DIR, 0700);
    return r == -EEXIST ? 0 : r;
}

int la_mark(const char *path, int on)
{
    if (!on) return drop(path);
    if (!strncmp(path, LA_DIR, sizeof LA_DIR - 1)) la_dir();
    return put_file(path, "1\n", 2, 0600);
}

/* ------------------------------------------------------------------ the password's file: one line,
 *   dvlogin1 scrypt LOGN R P SALT HASH SUM
 * SUM is the first 8 bytes of the SHA-256 of what is before it: a torn or damaged file is not a wrong password */
static void hex(char *o, const uint8_t *b, int n)
{
    static const char d[] = "0123456789abcdef";
    for (int i = 0; i < n; i++) { *o++ = d[b[i] >> 4]; *o++ = d[b[i] & 15]; }
    *o = 0;
}
static int unhex(uint8_t *o, const char *s, int n)
{
    for (int i = 0; i < 2 * n; i++) {
        int c = s[i], v = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
        if (v < 0) return -1;
        if (i & 1) o[i / 2] |= (uint8_t)v;
        else o[i / 2] = (uint8_t)(v << 4);
    }
    return 0;
}

static int line_make(char *b, size_t cap, const struct la_rec *r)
{
    char s[40], h[72], c[20];
    uint8_t sum[32];
    hex(s, r->salt, 16);
    hex(h, r->hash, 32);
    int n = ksnprintf(b, cap, "dvlogin1 scrypt %u %u %u %s %s ", r->logn, r->r, r->p, s, h);
    sha256(b, (size_t)n, sum);
    hex(c, sum, 8);
    return n + ksnprintf(b + n, cap - (size_t)n, "%s\n", c);
}

static int line_read(const char *b, int n, struct la_rec *r)
{
    static const char head[] = "dvlogin1 scrypt ";
    char again[256], *e;
    if (n < 100 || strncmp(b, head, sizeof head - 1)) return -1;
    memset(r, 0, sizeof *r);
    r->logn = (uint32_t)kstrtol(b + sizeof head - 1, &e, 10);
    r->r = (uint32_t)kstrtol(e, &e, 10);
    r->p = (uint32_t)kstrtol(e, &e, 10);
    if (r->logn < 10 || r->logn > 18 || r->r < 1 || r->r > 16 || r->p < 1 || r->p > 64) return -1;
    if (*e != ' ' || b + n - e < 1 + 32 + 1 + 64 + 1 + 16 + 1 || unhex(r->salt, e + 1, 16) || unhex(r->hash, e + 34, 32)) return -1;
    return line_make(again, sizeof again, r) == n && !memcmp(again, b, (size_t)n) ? 0 : -1;    /* the sum and every byte */
}

static void pw_path(char *b, size_t cap, int uid) { ksnprintf(b, cap, LA_PWFMT, uid); }
static void try_path(char *b, size_t cap, int uid) { ksnprintf(b, cap, LA_TRYFMT, uid); }

int la_load(int uid, int should, struct la_rec *rec)
{
    char b[256], path[64];
    struct la_rec t;
    pw_path(path, sizeof path, uid);
    int n = get_file(path, b, sizeof b);
    int rc = LA_DAMAGED;
    if (n == -ENOENT && !should) rc = LA_NONE;            /* anything else that cannot be read: it is not for us to open */
    else if (n > 0 && n < (int)sizeof b && !line_read(b, n, &t)) { rc = LA_SET; if (rec) *rec = t; }
    la_wipe(b, sizeof b);
    la_wipe(&t, sizeof t);
    return rc;
}

int la_set(int uid, const char *pw, size_t n)
{
    struct la_rec r;
    char b[256], path[64];
    if (n < LA_PW_MIN || n > LA_PW_MAX) return -EINVAL;
    memset(&r, 0, sizeof r);
    if (dv_syscall(318, (long)r.salt, sizeof r.salt, 0, 0, 0, 0) != (long)sizeof r.salt) return -EIO;    /* getrandom */
    r.logn = 14;
    r.r = 8;
    r.p = 1;
    uint64_t t0 = clock_ms();
    int rc = la_hash(pw, n, &r, r.hash);
    uint64_t t = clock_ms() - t0;
    if (rc) return rc;
    uint32_t p = (uint32_t)(300 / (t ? t : 1));           /* about 0.3 s on this computer */
    r.p = p < 1 ? 1 : p > 16 ? 16 : p;
    if (r.p > 1) rc = la_hash(pw, n, &r, r.hash);
    if (!rc) rc = la_dir();
    pw_path(path, sizeof path, uid);
    if (!rc) {
        int k = line_make(b, sizeof b, &r);
        rc = put_file(path, b, (size_t)k, 0600);
        if (!rc && la_load(uid, 1, 0) != LA_SET) rc = -EIO;       /* what was written reads back */
    }
    if (!rc) la_tries_put(uid, 0);
    la_wipe(&r, sizeof r);
    la_wipe(b, sizeof b);
    return rc;
}

int la_set_account(int uid, const char *pw, size_t n)
{
    struct acct a[ACCT_MAX];
    int rc = la_set(uid, pw, n);
    if (rc) return rc;
    int k = acct_load(a, ACCT_MAX), i = acct_find_uid(a, k, uid);
    if (i < 0) return 0;
    if (a[i].pw == AP_SET) return 0;
    a[i].pw = AP_SET;
    return acct_save(a, k);
}

int la_remove(int uid)
{
    char path[64], t[72];
    pw_path(path, sizeof path, uid);
    int a = drop(path);
    ksnprintf(t, sizeof t, "%s.new", path);
    drop(t);
    try_path(path, sizeof path, uid);
    drop(path);
    return a;
}

int la_tries(int uid)
{
    char b[16], path[64], *e;
    try_path(path, sizeof path, uid);
    int n = get_file(path, b, sizeof b - 1);
    if (n == -ENOENT) return 0;
    if (n <= 0) return LA_FREE;
    b[n] = 0;
    long v = kstrtol(b, &e, 10);
    return e == b || *e != '\n' || v < 0 ? LA_FREE : v > 1000 ? 1000 : (int)v;
}

int la_tries_put(int uid, int n)
{
    char b[16], path[64];
    try_path(path, sizeof path, uid);
    if (n <= 0) return drop(path);
    la_dir();
    return put_file(path, b, (size_t)ksnprintf(b, sizeof b, "%d\n", n), 0600);
}

int la_wait_s(int tries)
{
    static const int w[] = { 15, 30, 60, 120, 300 };
    int i = tries - LA_FREE;
    return i < 0 ? 0 : w[i > 4 ? 4 : i];
}

/* ------------------------------------------------------------------ the settings */
static int on_word(const char *v) { return *v == '1' || !strcmp(v, "yes") || !strcmp(v, "on") || !strcmp(v, "true"); }

void la_conf_load(struct la_conf *c)
{
    void *d = 0;
    size_t n = 0;
    memset(c, 0, sizeof *c);
    strlcpy(c->picture, "letter", sizeof c->picture);
    c->lock_min = 10;
    c->scale = 100;
    if (vfs_read_all(LA_CONF, &d, &n, 4096) || !d) return;
    for (char *l = d, *e; l && *l; l = e) {
        e = strchr(l, '\n');
        if (e) *e++ = 0;
        while (*l == ' ' || *l == '\t') l++;
        char *v = strchr(l, '=');
        if (!v || *l == '#') continue;
        *v++ = 0;
        for (char *t = v + strlen(v); t > v && (t[-1] == ' ' || t[-1] == '\r'); ) *--t = 0;
        if (!strncmp(l, "login.", 6)) l += 6;                   /* login.at_start= and at_start= are the same */
        if (!strcmp(l, "picture") && *v) strlcpy(c->picture, v, sizeof c->picture);
        else if (!strcmp(l, "at_start")) c->at_start = on_word(v);
        else if (!strcmp(l, "scale")) c->scale = acct_scale_fix((int)kstrtol(v, 0, 10));
        else if (!strcmp(l, "idle_url")) strlcpy(c->idle_url, v, sizeof c->idle_url);
        else if (!strcmp(l, "multi")) c->multi = on_word(v);
        else if (!strcmp(l, "default")) strlcpy(c->deflt, v, sizeof c->deflt);
        else if (!strcmp(l, "auto")) strlcpy(c->autoname, v, sizeof c->autoname);
        else if (!strcmp(l, "lock_after_min")) {
            long m = kstrtol(v, 0, 10);
            c->lock_min = m < 0 ? 0 : m > 1440 ? 1440 : (int)m;
        }
    }
    kmfree(d);
}

int la_conf_save(const struct la_conf *c)
{
    char b[700];
    int n = ksnprintf(b, sizeof b, "# the sign-in screen and the lock (Settings > Accounts)\nlogin.at_start=%d\nlogin.scale=%d\n"
                      "login.idle_url=%s\nlogin.multi=%d\nlogin.default=%s\nlogin.auto=%s\npicture=%s\nlock_after_min=%d\n",
                      c->at_start != 0, acct_scale_fix(c->scale), c->idle_url, c->multi != 0, c->deflt, c->autoname,
                      c->picture, c->lock_min);
    vfs_mkdir_p("/etc/devios", 0755);
    return put_file(LA_CONF, b, (size_t)n, 0644);
}

int la_conf_auto(const struct la_conf *c, const struct acct *a, int n)
{
    if (c->autoname[0]) {
        int i = acct_find(a, n, c->autoname);
        if (i >= 0) return i;
    }
    return c->at_start || n <= 0 ? -1 : 0;
}

int la_conf_pick(const struct la_conf *c, const struct acct *a, int n)
{
    int i = c->deflt[0] ? acct_find(a, n, c->deflt) : -1;
    return i >= 0 ? i : c->autoname[0] ? acct_find(a, n, c->autoname) : -1;
}

int la_hostname(char *out, size_t cap)
{
    char b[128];
    int n = get_file("/etc/hostname", b, sizeof b - 1), k = 0;
    if (n > 0) {
        b[n] = 0;
        for (int i = 0; i < n && b[i] && b[i] != '\n' && b[i] != '\r' && k + 1 < (int)cap; i++)
            if ((uint8_t)b[i] >= 32) out[k++] = b[i];
    }
    out[k] = 0;
    if (!k) strlcpy(out, "DeviOS", cap);
    return k;
}
