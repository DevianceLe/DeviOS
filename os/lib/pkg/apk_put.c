/* apk_put.c -- a change of Alpine's packages goes onto the disk as a whole, or not at all.
 *
 *   1. room      every download and every unpacked file must fit on the disk before the first byte is fetched
 *   2. fetch     each package into A_CACHE; it goes on where it stopped
 *   3. check     each against the signed index (the SHA-1 of its control member, C:Q1...), its files against the signed
 *                SHA-256 in there (datahash): all of them before anything is unpacked
 *   4. unpack    into A_STAGE, on the same file system, each file under a number (hashed once more on the way).
 *                Nothing outside that folder has changed so far: a failure, a Cancel, a full disk or a power cut here
 *                leaves everything as it was
 *   5. journal   A_JOURNAL: every rename, every file that goes, the records and /etc/apk/world, in order; written
 *                whole, synced, renamed to its name.  From here on the change is finished, whatever happens
 *   6. in place  the journal's lines one by one (each can be done twice), synced, then the journal goes
 * A cut in 6 is finished by the next start of the daemon, or by the next `apk` (apk_put_recover).  So there is the old
 * program or the new one, never half of each, and a program that runs keeps the files it has open.
 *
 * What never happens here:
 *   - a file of DeviOS is replaced or deleted (apk_owned: the signed release's list, linked folders followed; no list,
 *     no change).  A command of the package that DeviOS has too, at that path or by that name in /usr/bin or /usr/sbin,
 *     goes to A_SIDE instead (unix-tools: GNU's od beside DeviOS's own), so DeviOS's stays the one on PATH;
 *   - what the owner wrote goes: a changed file in /etc stays, and the package's own comes beside it as .apk-new when
 *     it differs from the last one; a file nobody owns is moved to .apk-save, not overwritten; /home is out of reach;
 *   - a library goes that a program still needs: what a newer version of its package no longer has stays, with a record
 *     of its own ("libfoo@1.2-r0"), until nothing needs it (apk.c decides, oldlibs).
 * Package scripts are not run (each is logged). */
#include "apk_int.h"
#include "update_int.h"
#include "debug.h"
#include "task.h"
#include "clock.h"
#include "crypto.h"
#include "net.h"
#include "browser.h"
#include "sw_ring3.h"
void sw_size(uint64_t bytes, char *out, size_t cap);     /* sw_ui.c: it knows GB */

#define NR_readlink 89
#define NEWP(k) (-10 - (k))                       /* ptab.who of the k-th package of the change */
#define ROOM_SPARE (16u << 20)                    /* left free besides: folders, the journal, the rest of the system */

/* ================================================================ text */
struct tb { char *s; size_t n, cap; int err; };
static void tb_add(struct tb *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void tb_add(struct tb *b, const char *fmt, ...)
{
    __builtin_va_list ap;
    for (;;) {
        size_t room = b->cap - b->n;
        __builtin_va_start(ap, fmt);
        int k = b->s ? kvsnprintf(b->s + b->n, room, fmt, ap) : -1;
        __builtin_va_end(ap);
        if (k >= 0 && (size_t)k < room) { b->n += (size_t)k; return; }
        size_t nc = b->cap ? b->cap * 2 : 4096;
        while (k > 0 && nc < b->n + (size_t)k + 1) nc *= 2;
        char *ns = krealloc(b->s, nc);
        if (!ns) { b->err = -ENOMEM; return; }
        b->s = ns;
        b->cap = nc;
    }
}

static int slen_eq(const char *a, size_t an, const char *b) { return strlen(b) == an && !memcmp(a, b, an); }

static uint32_t fnv(const char *s)
{
    uint32_t h = 2166136261u;
    while (*s) h = (h ^ (uint8_t)*s++) * 16777619u;
    return h;
}

/* =============================================================== a table of paths */
struct ptab {
    char **path;
    const char **sum;                             /* its recorded Q1 sum (points into a record), or 0 */
    int *who;                                     /* the installed package, or NEWP(k) */
    int *num;                                     /* its number in A_STAGE, -1 none */
    int32_t *head, *next;
    int n, cap;
};

static void pt_free(struct ptab *t)
{
    for (int i = 0; i < t->n; i++) kmfree(t->path[i]);
    kmfree(t->path); kmfree(t->sum); kmfree(t->who); kmfree(t->num); kmfree(t->head); kmfree(t->next);
    memset(t, 0, sizeof *t);
}

static int pt_find(const struct ptab *t, const char *path)
{
    if (!t->head) return -1;
    for (int32_t i = t->head[fnv(path) & 0xffff]; i >= 0; i = t->next[i])
        if (!strcmp(t->path[i], path)) return i;
    return -1;
}

static int pt_set(struct ptab *t, const char *path, int who, int num, const char *sum)
{
    int i = pt_find(t, path);
    if (i < 0) {
        if (t->n == t->cap) {
            int nc = t->cap ? t->cap * 2 : 4096;
            void *a = krealloc(t->path, (size_t)nc * sizeof *t->path);
            if (a) t->path = a;
            void *b = a ? krealloc(t->sum, (size_t)nc * sizeof *t->sum) : 0;
            if (b) t->sum = b;
            void *c = b ? krealloc(t->who, (size_t)nc * sizeof *t->who) : 0;
            if (c) t->who = c;
            void *d = c ? krealloc(t->num, (size_t)nc * sizeof *t->num) : 0;
            if (d) t->num = d;
            void *e = d ? krealloc(t->next, (size_t)nc * sizeof *t->next) : 0;
            if (!e) return -ENOMEM;
            t->next = e;
            t->cap = nc;
        }
        if (!t->head) {
            t->head = kmalloc(sizeof(int32_t) << 16);
            if (!t->head) return -ENOMEM;
            memset(t->head, 0xff, sizeof(int32_t) << 16);
        }
        i = t->n;
        if (!(t->path[i] = kstrdup(path))) return -ENOMEM;
        uint32_t h = fnv(path) & 0xffff;
        t->next[i] = t->head[h];
        t->head[h] = i;
        t->n++;
    }
    t->who[i] = who;
    t->num[i] = num;
    t->sum[i] = sum;
    return 0;
}

/* ================================================================ whose file is it */
static struct uman dv_list;                       /* the installed release: every file of DeviOS */
static int dv_state;                              /* 0 not read, 1 read, 2 not an installed system: what is there is DeviOS's */
static char rd_dir[VFS_PATH_MAX], rd_real[VFS_PATH_MAX];      /* the last folder looked at, and where it really is */

void apk_owns_free(void)
{
    if (dv_state) upd_man_free(&dv_list);
    memset(&dv_list, 0, sizeof dv_list);
    dv_state = 0;
    rd_dir[0] = rd_real[0] = 0;
}

int apk_owns_load(void)
{
    static struct vfs_stat was;
    struct vfs_stat st;
    int there = !vfs_stat(P_LIST, &st);
    rd_dir[0] = rd_real[0] = 0;                           /* folders may have changed meanwhile */
    if (dv_state == 1 && there && st.mtime == was.mtime && st.size == was.size && st.ino == was.ino) return 0;
    apk_owns_free();
    int rc = upd_list_load(&dv_list);
    if (!rc && dv_list.n > 0) { dv_state = 1; was = st; return 0; }
    if (!upd_installed()) { dv_state = 2; return 0; }
    upd_man_free(&dv_list);
    memset(&dv_list, 0, sizeof dv_list);
    say("apk: DeviOS's own list of files can't be read (%s); nothing is installed or removed without it", kstrerror(rc ? rc : -ENOENT));
    words("DeviOS can't read the list of its own files, so nothing was changed. Check DeviOS's files under Updates.");
    return rc ? rc : -ENOENT;
}

static long readlink_(const char *p, char *b, size_t cap)
{
    long n = dv_syscall(NR_readlink, (long)p, (long)b, (long)cap - 1, 0, 0, 0);
    b[n > 0 ? n : 0] = 0;
    return n;
}

/* dir with its links followed; what does not exist yet stays as it is written */
static int real_of(const char *dir, char *out, size_t cap)
{
    char *rest = kmalloc(VFS_PATH_MAX), *lt = kmalloc(2 * VFS_PATH_MAX);
    int hops = 0, rc = 0, there = 1;
    size_t o = 0;
    if (!rest || !lt) { kmfree(rest); kmfree(lt); return -ENOMEM; }
    strlcpy(rest, dir, VFS_PATH_MAX);
    out[0] = 0;
    for (char *s = rest; !rc; ) {
        while (*s == '/') s++;
        if (!*s) break;
        size_t l = 0;
        while (s[l] && s[l] != '/') l++;
        if (l == 1 && s[0] == '.') { s += l; continue; }
        if (l == 2 && s[0] == '.' && s[1] == '.') {
            while (o && out[--o] != '/') {}
            out[o] = 0;
            s += l;
            continue;
        }
        if (o + l + 2 > cap) { rc = -ENAMETOOLONG; break; }
        size_t was = o;
        out[o++] = '/';
        memcpy(out + o, s, l);
        o += l;
        out[o] = 0;
        s += l;
        struct vfs_stat st;
        if (!there || vfs_lstat(out, &st)) { there = 0; continue; }
        if (!S_ISLNK(st.mode)) continue;
        if (++hops > 16) { rc = -ELOOP; break; }
        if (readlink_(out, lt, VFS_PATH_MAX) <= 0) { rc = -EIO; break; }
        o = lt[0] == '/' ? 0 : was;
        out[o] = 0;
        strlcat(lt, "/", 2 * VFS_PATH_MAX);
        strlcat(lt, s, 2 * VFS_PATH_MAX);
        if (strlen(lt) >= VFS_PATH_MAX) { rc = -ENAMETOOLONG; break; }
        strlcpy(rest, lt, VFS_PATH_MAX);
        s = rest;
    }
    kmfree(rest);
    kmfree(lt);
    return rc;
}

/* where path really lies: 0 and *real (its own path when no folder is a link) */
static int real_path(const char *path, char *real, size_t cap)
{
    const char *sl = strrchr(path, '/');
    size_t l = sl ? (size_t)(sl - path) : 0;
    if (!sl || l >= sizeof rd_dir) return -EINVAL;
    if (!l) { strlcpy(real, path, cap); return 0; }
    if (strlen(rd_dir) != l || memcmp(rd_dir, path, l)) {
        char d[VFS_PATH_MAX];
        memcpy(d, path, l);
        d[l] = 0;
        rd_dir[0] = 0;
        int rc = real_of(d, rd_real, sizeof rd_real);
        if (rc) return rc;
        strlcpy(rd_dir, d, sizeof rd_dir);
    }
    if (strlen(rd_real) + strlen(sl) + 1 > cap) return -ENAMETOOLONG;
    ksnprintf(real, cap, "%s%s", rd_real, sl);
    return 0;
}

int apk_owned(const char *path)
{
    char r[VFS_PATH_MAX];
    if (!dv_state && apk_owns_load()) return 1;           /* no list: every file counts as DeviOS's */
    if (dv_state != 1) return 0;
    if (upd_ufind(dv_list.f, dv_list.n, path)) return 1;
    if (real_path(path, r, sizeof r)) return 1;
    return strcmp(r, path) && upd_ufind(dv_list.f, dv_list.n, r);
}

int apk_has_lib(const char *name, size_t n)
{
    static const char *const dir[] = { "/usr/lib", "/lib" };
    char p[256];
    if (!n || n > 160 || memchr(name, '/', n)) return 0;
    if (!dv_state && apk_owns_load()) return 0;
    if (dv_state != 1) return 0;
    for (int i = 0; i < 2; i++) {
        ksnprintf(p, sizeof p, "%s/%.*s", dir[i], (int)n, name);
        if (upd_ufind(dv_list.f, dv_list.n, p)) return 1;
    }
    return 0;
}

/* 0: outside the places a package may write (a folder there is left alone; a file there refuses the package) */
static int path_area(const char *p)
{
    static const char *const no[] = { "/dev/", "/proc/", "/sys/", "/tmp/", "/mnt/", "/media/", "/home/", "/root/",
                                      "/var/lib/devios/", "/var/lib/dvpkg/", "/var/cache/dvpkg/", "/var/cache/dvupd/",
                                      "/boot/", "/etc/apk/" };
    char d[VFS_PATH_MAX];
    ksnprintf(d, sizeof d, "%s/", p);                     /* the folder itself too */
    for (size_t i = 0; i < KARRAY_SIZE(no); i++) if (!strncmp(d, no[i], strlen(no[i]))) return 0;
    return 1;
}

static int path_safe(const char *p)
{
    size_t l = strlen(p);
    if (l < 2 || l >= VFS_PATH_MAX - 16 || p[0] != '/') return 0;
    for (const char *q = p; *q; q++) {
        if ((unsigned char)*q < 32) return 0;             /* a line of the journal and of the record */
        if (q[0] == '/' && (q[1] == '/' || (q[1] == '.' && (q[2] == '/' || !q[2] || (q[2] == '.' && (q[3] == '/' || !q[3]))))))
            return 0;
    }
    return path_area(p);
}

/* where an archive name goes in DeviOS: its own path, except /bin, which is DeviOS's synthetic folder of native
 * programs on every kind of root (no real file can be made there): /bin/X goes to /usr/bin/X (on PATH the same way);
 * the record lists the path the file really has */
static void apath(const char *name, char *out, size_t cap)
{
    while (*name == '/') name++;
    if (!strcmp(name, "bin")) strlcpy(out, "/usr/bin", cap);
    else if (!strncmp(name, "bin/", 4)) ksnprintf(out, cap, "/usr/bin/%s", name + 4);
    else ksnprintf(out, cap, "/%s", name);
}

/* unix-tools: Alpine's command where DeviOS has its own of that name (coreutils' od, pciutils' lspci, curl).  Not on PATH:
 * DeviOS's stays the command scripts and the system run; /usr/alpine/bin/lspci -vv is Alpine's (docs/unix-tools.md) */
#define A_SIDE_TOP "/usr/alpine"
#define A_SIDE A_SIDE_TOP "/bin"

/* path (where an archive name goes) is a command that DeviOS has too: 1, with DeviOS's file in dv and the side path in
 * side.  By its path (DeviOS owns it) or by its name: /sbin/swapon of util-linux beside DeviOS's /usr/bin/swapon */
static int side_of(const char *path, int dvs, char *dv, char *side, size_t cap)
{
    static const char *const cmd[] = { "/usr/bin", "/usr/sbin", "/sbin" };
    const char *n = strrchr(path, '/');
    size_t dl = n ? (size_t)(n - path) : 0;
    int in = 0;
    for (size_t i = 0; i < KARRAY_SIZE(cmd); i++) in |= dl == strlen(cmd[i]) && !memcmp(path, cmd[i], dl);
    if (!in || !n[1] || strlen(A_SIDE) + strlen(n) + 1 > cap) return 0;
    if (dvs) strlcpy(dv, path, cap);
    else {
        int own = 0;
        for (size_t i = 0; i < 2 && !own; i++) {
            if (strlen(cmd[i]) + strlen(n) + 1 > cap) return 0;
            ksnprintf(dv, cap, "%s%s", cmd[i], n);
            own = strcmp(dv, path) && dv_state == 1 && apk_owned(dv);
        }
        if (!own) return 0;
    }
    ksnprintf(side, cap, A_SIDE "%s", n);
    return 1;
}

/* a link's target as an absolute path, as it is in DeviOS (a relative one is meant from the link's folder in the archive,
 * and /bin/X is /usr/bin/X); a target that is itself a command gone to A_SIDE: that one */
static void side_target(const struct apk_tent *e, char *out, size_t cap)
{
    char t[VFS_PATH_MAX], r[VFS_PATH_MAX], dv[VFS_PATH_MAX], sd[VFS_PATH_MAX];
    const char *sl = strrchr(e->name, '/');
    size_t o = 0;
    if (e->link[0] == '/') strlcpy(t, e->link, sizeof t);
    else ksnprintf(t, sizeof t, "/%.*s/%s", sl ? (int)(sl - e->name) : 0, e->name, e->link);
    r[0] = 0;
    for (char *s = t; *s; ) {                                 /* . and .. by the names alone */
        while (*s == '/') s++;
        size_t l = 0;
        while (s[l] && s[l] != '/') l++;
        if (!l) break;
        if (l == 2 && s[0] == '.' && s[1] == '.') { while (o && r[--o] != '/') {} r[o] = 0; }
        else if (!(l == 1 && s[0] == '.') && o + l + 2 < sizeof r) { r[o++] = '/'; memcpy(r + o, s, l); o += l; r[o] = 0; }
        s += l;
    }
    apath(r[0] ? r : "/", out, cap);
    if (side_of(out, apk_owned(out), dv, sd, sizeof sd)) strlcpy(out, sd, cap);
}

/* ================================================================ sums */
static void q1_digest(const uint8_t h[20], char out[32])
{
    static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    uint8_t x[21];
    int o = 2;
    memcpy(x, h, 20);
    x[20] = 0;
    out[0] = 'Q';
    out[1] = '1';
    for (int i = 0; i < 21; i += 3) {
        uint32_t v = (uint32_t)x[i] << 16 | (uint32_t)x[i + 1] << 8 | x[i + 2];
        out[o++] = b64[v >> 18 & 63];
        out[o++] = b64[v >> 12 & 63];
        out[o++] = i + 1 < 20 ? b64[v >> 6 & 63] : '=';
        out[o++] = i + 2 < 20 ? b64[v & 63] : '=';
    }
    out[o] = 0;
}

static void q1(const void *d, size_t n, char out[32])
{
    uint8_t h[20];
    crypto_hash(&crypto_sha1_desc, d, n, h);
    q1_digest(h, out);
}

/* a file's sum as a record has it (a link: of its target); -errno: it can't be read */
static int path_q1(const char *path, char out[32])
{
    struct vfs_stat st;
    union crypto_hash_ctx c;
    uint8_t h[20];
    int rc = vfs_lstat(path, &st);
    out[0] = 0;
    if (rc) return rc;
    if (S_ISLNK(st.mode)) {
        char t[VFS_PATH_MAX];
        long n = readlink_(path, t, sizeof t);
        if (n <= 0) return -EIO;
        q1(t, (size_t)n, out);
        return 0;
    }
    if (!S_ISREG(st.mode)) return -EINVAL;
    uint8_t *b = kmalloc(65536);
    vfs_file *f = b ? vfs_open(path, O_RDONLY, 0, &rc) : 0;
    if (!f) { kmfree(b); return rc ? rc : -ENOMEM; }
    crypto_sha1_desc.init(&c);
    for (;;) {
        ssize_t r = vfs_read(f, b, 65536);
        if (r <= 0) { rc = (int)r; break; }
        crypto_sha1_desc.update(&c, b, (size_t)r);
        task_yield();
    }
    vfs_close(f);
    kmfree(b);
    if (rc < 0) return rc;
    crypto_sha1_desc.final(&c, h);
    q1_digest(h, out);
    return 0;
}

/* ================================================================ fetching */
static int url_parts(const char *url, char *host, size_t hcap, uint16_t *port, const char **path)
{
    const char *h, *e, *c;
    size_t hl;
    if (strncmp(url, "http://", 7)) return -EPROTONOSUPPORT;
    h = url + 7;
    e = strchr(h, '/');
    if (!e) e = h + strlen(h);
    c = memchr(h, ':', (size_t)(e - h));
    hl = (size_t)((c ? c : e) - h);
    if (!hl || hl >= hcap) return -EINVAL;
    memcpy(host, h, hl);
    host[hl] = 0;
    *port = c ? (uint16_t)kstrtoul(c + 1, 0, 10) : 80;
    *path = *e ? e : "/";
    return 0;
}

static const char *hdr_val(const char *hdrs, const char *name)
{
    size_t nl = strlen(name);
    for (const char *l = hdrs; l && *l; ) {
        if (!strncasecmp(l, name, nl) && l[nl] == ':') {
            l += nl + 1;
            while (*l == ' ') l++;
            return l;
        }
        l = strchr(l, '\n');
        if (l) l++;
    }
    return 0;
}

static void said(const char *label, uint64_t got, uint64_t total, uint64_t *shown)
{
    if (total < (4u << 20) || got < *shown + total / 10) return;
    *shown = got;
    say("  %s: %llu of %llu MB", label, (unsigned long long)(got >> 20), (unsigned long long)(total >> 20));
}

/* what this change fetches: the window's "12.3 of 85.0 MB" */
static uint64_t g_done, g_total;
static const char *g_name;

/* An automatic download makes room, as update.c's does (make_room there): at most twice a second it looks at what
 * other programs received meanwhile; if that is more than a trickle, it leaves the line to them for a while. */
int apk_polite;
static uint64_t if_rx(void)                               /* bytes the whole system received (without lo) */
{
    void *d = 0;
    size_t n = 0;
    uint64_t rx = 0;
    if (vfs_read_all("/proc/net/dev", &d, &n, 8192)) return 0;
    for (char *l = d; l && *l; ) {
        char *e = strchr(l, '\n'), *c = strchr(l, ':');
        while (*l == ' ') l++;
        if (c && (!e || c < e) && strncmp(l, "lo:", 3)) rx += (uint64_t)kstrtoull(c + 1, 0, 10);
        l = e ? e + 1 : 0;
    }
    kmfree(d);
    return rx;
}
uint64_t apk_net_rx(void) { return if_rx(); }

static void give_way(uint64_t own)                        /* own: the bytes this download got since it began */
{
    static uint64_t t0, rx0, own0;
    uint64_t now = clock_ms();
    if (!apk_polite) return;
    if (own < own0) { t0 = 0; own0 = 0; }                 /* another download */
    if (t0 && now - t0 < 500) return;
    uint64_t rx = if_rx(), dt = t0 ? now - t0 : 1;
    uint64_t mine = (own - own0) * 107 / 100 + (256u << 10);      /* the packets' headers, and what waits unread */
    uint64_t others = t0 && rx > rx0 + mine ? (rx - rx0 - mine) * 1000 / dt : 0;
    if (others > 12000)
        for (uint64_t i = 0; i < dt * 3 / 100 + 10 && i < 100 && !apk_cancelled(); i++) task_sleep_ms(100);
    t0 = clock_ms();
    rx0 = if_rx();
    own0 = own;
}

static const char *net_word(int rc)
{
    return rc == -ETIMEDOUT ? "no answer in time" : rc == -ECONNREFUSED ? "connection refused" : kstrerror(rc);
}

/* GET url into part, from part's size on (Range).  0 when part holds want bytes. */
static int http_get(const char *url, const char *part, uint64_t want, const char *label)
{
    char host[128], req[900];
    const char *path;
    uint16_t port;
    uint32_t ip;
    struct vfs_stat st;
    uint64_t from = vfs_stat(part, &st) ? 0 : st.size, got, shown = 0, base = g_done;
    uint8_t *buf = 0;
    size_t hl = 0;
    int rc, n, status, still = 0;
    vfs_file *f = 0;
    char *body;
    net_sock sk;
    if ((rc = url_parts(url, host, sizeof host, &port, &path))) return rc;
    if (from >= want) from = 0;
    if (net_parse_ip(host, &ip)) {
        int k = net_resolve(host, &ip, 1, 10000);
        if (k <= 0) { say("apk: can't find %s", host); return -EHOSTUNREACH; }
    }
    sk = net_socket(NET_TCP);
    if (sk < 0) return (int)sk;
    if ((rc = net_connect(sk, ip, port, 10000)) < 0) { say("apk: can't reach %s:%u (%s)", host, port, net_word(rc)); net_close(sk); return rc; }
    n = ksnprintf(req, sizeof req, "GET %s HTTP/1.1\r\nHost: %s:%u\r\nUser-Agent: DeviOS-apk/1\r\nConnection: close\r\n", path, host, port);
    if (from) n += ksnprintf(req + n, sizeof req - (size_t)n, "Range: bytes=%llu-\r\n", (unsigned long long)from);
    n += ksnprintf(req + n, sizeof req - (size_t)n, "\r\n");
    if ((size_t)n >= sizeof req) { rc = -ENAMETOOLONG; goto out; }
    for (int o = 0; o < n; ) {
        ssize_t w = net_send(sk, req + o, (size_t)(n - o), 0);
        if (w <= 0) { rc = w < 0 ? (int)w : -EIO; goto out; }
        o += (int)w;
    }
    buf = kmalloc(65537);
    if (!buf) { rc = -ENOMEM; goto out; }
    for (;;) {                                            /* the header block */
        ssize_t r = net_recv(sk, buf + hl, 65536 - hl, 0, 1000);
        if (apk_cancelled()) { rc = -ECANCELED; goto out; }
        if (r == -ETIMEDOUT && ++still < 30) continue;
        if (r <= 0) { rc = r < 0 ? (int)r : -ECONNRESET; goto out; }
        still = 0;
        hl += (size_t)r;
        buf[hl] = 0;
        body = strstr((char *)buf, "\r\n\r\n");
        if (body) break;
        if (hl == 65536) { rc = -EPROTO; goto out; }
    }
    *body = 0;
    body += 4;
    status = strncmp((char *)buf, "HTTP/1.", 7) ? 0 : (int)kstrtol((char *)buf + 9, 0, 10);
    if (hdr_val((char *)buf, "Transfer-Encoding")) { say("apk: %s: a chunked answer (not expected from the panel)", label); rc = -EPROTO; goto out; }
    if (status == 200) { g_total += from; from = 0; }     /* the server sends it all again */
    else if (status == 206) {
        const char *cr = hdr_val((char *)buf, "Content-Range");
        if (!cr || strncmp(cr, "bytes ", 6) || kstrtoull(cr + 6, 0, 10) != from) { rc = -EPROTO; goto out; }
        say("  %s: going on from %llu MB", label, (unsigned long long)(from >> 20));
    } else if (status == 416) {                           /* the piece here is not of this file: from the start next time */
        vfs_unlink(part);
        rc = -EPROTO;
        goto out;
    } else {
        say("apk: the server answered %d for %s", status, url);
        rc = status == 404 ? -ENOENT : -EPROTO;
        goto out;
    }
    f = vfs_open(part, O_WRONLY | O_CREAT | (from ? O_APPEND : O_TRUNC), 0644, &rc);
    if (!f) goto out;
    got = from;
    {
        size_t k = hl - (size_t)(body - (char *)buf);
        if (k > want - got) k = (size_t)(want - got);
        if (k) {
            ssize_t w = vfs_write(f, body, k);
            if (w != (ssize_t)k) { rc = w < 0 ? (int)w : -ENOSPC; goto out; }
            got += k;
        }
    }
    still = 0;
    while (got < want) {
        ssize_t r = net_recv(sk, buf, want - got < 65536 ? (size_t)(want - got) : 65536, 0, 1000), w;
        if (apk_cancelled()) { rc = -ECANCELED; break; }
        if (r == -ETIMEDOUT && ++still < 30) continue;
        if (r < 0) { rc = (int)r; break; }
        if (r == 0) break;
        still = 0;
        w = vfs_write(f, buf, (size_t)r);
        if (w != r) { rc = w < 0 ? (int)w : -ENOSPC; break; }
        got += (uint64_t)r;
        said(label, got, want, &shown);
        g_done = base + (got - from);
        apk_progress(APK_PH_FETCH, g_done, g_total, g_name);
        give_way(got - from);
        task_yield();
    }
    if (!rc && got != want) {
        say("apk: %s: the download stopped at %llu of %llu bytes (it goes on from there)", label,
            (unsigned long long)got, (unsigned long long)want);
        rc = -ECONNRESET;
    }
out:
    if (f) vfs_close(f);
    kmfree(buf);
    net_close(sk);
    return rc;
}

static void cache_path(const struct apk_pkg *p, char *out, size_t cap)
{
    ksnprintf(out, cap, A_CACHE "/%s-%s.apk", p->name, p->ver);
}

int apk_cached(const struct apk_pkg *p, uint64_t *part)
{
    char f[VFS_PATH_MAX];
    struct vfs_stat st;
    cache_path(p, f, sizeof f);
    if (part) *part = 0;
    if (!vfs_stat(f, &st) && st.size == p->size) { if (part) *part = p->size; return 1; }
    strlcat(f, ".part", sizeof f);
    if (part && !vfs_stat(f, &st) && st.size < p->size) *part = st.size;
    return 0;
}

/* one package file into the cache, whole (S: bytes) */
static int dl_pkg(const struct apk_pkg *p)
{
    char path[VFS_PATH_MAX], part[VFS_PATH_MAX], url[420], label[96];
    int rc = -ENOENT;
    cache_path(p, path, sizeof path);
    ksnprintf(part, sizeof part, "%s.part", path);
    ksnprintf(label, sizeof label, "%s %s", p->name, p->ver);
    g_name = p->name;
    say("Fetching %s (%llu KB)", label, (unsigned long long)(p->size + 1023) / 1024);
    for (int k = 0; rc == -ENOENT; k++) {                 /* the next place when this one doesn't have it */
        int r2 = apk_repo_url(p->repo, k, url, sizeof url);
        if (r2) return k ? rc : r2;
        ksnprintf(url + strlen(url), sizeof url - strlen(url), "/x86_64/%s-%s.apk", p->name, p->ver);
        if (strncmp(url, "http://", 7)) {                 /* https: in memory (br_fetch) */
            uint8_t *b = 0;
            size_t n = 0;
            rc = apk_fetch(url, (size_t)p->size + 1, &b, &n);
            if (!rc) rc = n == p->size ? vfs_write_all(part, b, n) : -EPROTO;
            kmfree(b);
            if (!rc) { g_done += n; apk_progress(APK_PH_FETCH, g_done, g_total, g_name); }
            continue;
        }
        for (int bad = 0;;) {                             /* the line broke: go on from there, a few times */
            uint64_t a, b;
            apk_cached(p, &a);
            rc = http_get(url, part, p->size, label);
            if (!rc || rc == -ENOENT || rc == -ECANCELED || rc == -ENOSPC || rc == -ENOMEM || rc == -EROFS || rc == -EIO) break;
            apk_cached(p, &b);
            bad = b > a ? 1 : bad + 1;
            if (bad >= 4) break;
            say("  %s: the network broke (%s); going on", label, net_word(rc));
            for (int i = 0; i < 20 * bad && !apk_cancelled(); i++) task_sleep_ms(100);
            if (apk_cancelled()) { rc = -ECANCELED; break; }
        }
    }
    if (!rc) rc = vfs_rename(part, path);
    return rc;
}

/* ================================================================ checking */
struct frd {
    vfs_file *f;
    uint64_t off, end;
    union crypto_hash_ctx h;
};
static long frd_read(void *arg, uint8_t *buf, size_t cap)
{
    struct frd *r = arg;
    ssize_t n;
    if (r->off >= r->end) return 0;
    if (apk_cancelled()) return -ECANCELED;
    if (cap > r->end - r->off) cap = (size_t)(r->end - r->off);
    n = vfs_pread(r->f, buf, cap, r->off);
    if (n <= 0) return n < 0 ? (long)n : -EIO;
    crypto_sha256_desc.update(&r->h, buf, (size_t)n);
    r->off += (uint64_t)n;
    return (long)n;
}

/* the fetched file is the one the signed index means, and its files are the ones its makers packed */
static int check_pkg(struct apk_chg *c)
{
    const struct apk_pkg *p = c->p;
    char path[VFS_PATH_MAX], why[160], hex[65], want[65] = "", repl[600] = "";
    uint8_t *head = 0, *b = 0, h[32], q[20], ck[24];
    struct apk_signed s;
    struct apk_tar t;
    struct apk_tent *e = 0;
    struct frd r;
    uint64_t hl;
    int rc = 0;
    memset(&s, 0, sizeof s);
    memset(&r, 0, sizeof r);
    cache_path(p, path, sizeof path);
    say("Checking %s %s", p->name, p->ver);
    r.f = vfs_open(path, O_RDONLY, 0, &rc);
    if (!r.f) return rc ? rc : -EIO;
    /* the signature and control members (small) from the head of the file */
    hl = p->size < (4u << 20) ? p->size : (4u << 20);
    head = kmalloc((size_t)hl + 1);
    e = kmalloc(sizeof *e);
    b = kmalloc(65536);
    if (!head || !e || !b) { rc = -ENOMEM; goto out; }
    if (vfs_pread(r.f, head, (size_t)hl, 0) != (ssize_t)hl) { rc = -EIO; goto out; }
    if ((rc = apk_split(head, (size_t)hl, 4u << 20, &s, why, sizeof why))) { say("apk: %s: %s (refused)", p->name, why); rc = -EBADMSG; goto out; }
    crypto_hash(&crypto_sha1_desc, s.body, s.blen, q);
    if (strncmp(p->csum, "Q1", 2) || apk_b64dec(p->csum + 2, strlen(p->csum + 2), ck, sizeof ck) != 20 || memcmp(ck, q, 20)) {
        say("apk: %s %s does not match the signed index (refused)", p->name, p->ver);
        rc = -EBADMSG;
        goto out;
    }
    c->data_off = (uint64_t)(s.body - head) + s.blen;
    t.p = s.btar; t.n = s.btar_len; t.off = 0; t.hdr_only = 0;
    while (apk_tar_next(&t, e) == 1) {
        if (!strcmp(e->name, ".PKGINFO")) {
            const char *ps = (const char *)e->data, *pe = ps + e->size, *k, *v;
            size_t kl, vl;
            while (apk_kv_next(&ps, pe, &k, &kl, &v, &vl)) {
                if (kl == 8 && !memcmp(k, "datahash", 8) && vl == 64) { memcpy(want, v, 64); want[64] = 0; }
                if (kl == 8 && !memcmp(k, "replaces", 8) && strlen(repl) + vl + 2 < sizeof repl) {
                    size_t o;
                    strlcat(repl, " ", sizeof repl);
                    o = strlen(repl);
                    memcpy(repl + o, v, vl);
                    repl[o + vl] = 0;
                }
            }
        } else if (e->name[0] == '.' && e->type == '0') {
            klog(KLOG_NOTICE, "apk: script %s %s not run", p->name, e->name);
        }
    }
    r.off = c->data_off;
    r.end = p->size;
    crypto_sha256_desc.init(&r.h);
    for (long k; (k = frd_read(&r, b, 65536)) != 0; ) {
        if (k < 0) { rc = (int)k; goto out; }
        task_yield();
    }
    crypto_sha256_desc.final(&r.h, h);
    upd_hex32(h, hex);
    if (!want[0] || strcmp(hex, want)) {
        say("apk: %s %s: its files do not match its signed checksum (refused)", p->name, p->ver);
        rc = -EBADMSG;
        goto out;
    }
    memcpy(c->hash, want, 65);
    kmfree(c->repl);
    c->repl = kstrdup(repl[0] ? repl + 1 : "");
    if (!c->repl) rc = -ENOMEM;
out:
    vfs_close(r.f);
    kmfree(head);
    kmfree(b);
    kmfree(e);
    apk_signed_free(&s);
    return rc;
}

/* room for everything at once: what is still to fetch, and every file unpacked beside the old one */
static int room(uint64_t fetch, uint64_t disk, const char *what)
{
    struct vfs_statfs fs;
    uint64_t need = fetch + disk + disk / 16 + ROOM_SPARE, have;
    char a[24], b[24];
    int rc = vfs_mkdir_p(A_CACHE, 0755);
    if (rc) { say("apk: can't write %s (%s)", A_CACHE, kstrerror(rc)); return rc; }
    if (vfs_statfs(A_CACHE, &fs)) return 0;
    have = fs.bavail * fs.bsize;
    if (have >= need) return 0;
    sw_size(need, a, sizeof a);
    sw_size(have, b, sizeof b);
    say("apk: %s needs %s free, and the disk has %s", what, a, b);
    words("It needs %s of room, and the disk has %s free. Delete something you no longer need, then try again.", a, b);
    return -ENOSPC;
}

int apk_get(struct apk_chg *v, int n)
{
    uint64_t left = 0, disk = 0;
    int rc, cnt = 0;
    for (int i = 0; i < n; i++) {
        uint64_t part;
        if (!v[i].p) continue;
        if (!apk_cached(v[i].p, &part)) left += v[i].p->size - part;
        disk += v[i].p->isize;
        cnt++;
    }
    if (!cnt) return 0;
    if ((rc = room(left, disk, cnt == 1 ? "it" : "this change"))) return rc;
    g_done = 0;
    g_total = left;
    g_name = 0;
    apk_progress(APK_PH_FETCH, 0, left, 0);
    for (int i = 0; i < n; i++) {
        const struct apk_pkg *p = v[i].p;
        if (!p) continue;
        for (int again = 0;; again = 1) {
            uint64_t part;
            char path[VFS_PATH_MAX];
            int had = apk_cached(p, &part);
            if (apk_cancelled()) return -ECANCELED;
            if (!had && (rc = dl_pkg(p))) return rc;
            if ((rc = check_pkg(&v[i])) != -EBADMSG) break;
            cache_path(p, path, sizeof path);
            vfs_unlink(path);                             /* it is of no use to anybody */
            if (again || (!had && !part)) {
                words("What the server sent for %s is not what its makers signed, so nothing was installed.", p->name);
                return rc;
            }
            say("  %s: fetching it again", p->name);      /* it was here from before: perhaps only that copy is bad */
            g_total += p->size;
        }
        if (rc) return rc;
    }
    return 0;
}

/* ================================================================ unpacking beside */
struct stg {
    struct apk_chg *v;
    int n;
    struct apk_inst *iv;
    int in;
    struct ptab now;                              /* who has a path when the change is done */
    struct ptab was;                              /* the files of what goes or changes, with their sums */
    struct tb jr, late, tail;                     /* the journal; its lines after the deletions, and the last ones */
    int num;                                      /* files in A_STAGE */
    uint64_t done, total;
};

struct xst {
    struct stg *s;
    int k;
    const struct apk_pkg *p;
    struct tb rec;
    char dir[VFS_PATH_MAX];                       /* the record's last F: */
    char par[VFS_PATH_MAX];                       /* the last folder whose way was looked at */
    char path[VFS_PATH_MAX], tmp[VFS_PATH_MAX];
    vfs_file *f;
    int num, skip;
    union crypto_hash_ctx h;
    int skipped, kept, moved, side;
};

static void stage_path(int num, char *out, size_t cap) { ksnprintf(out, cap, A_STAGE "/%03x/%x", num >> 8, num); }

static int stage_new(struct stg *s, char *out, size_t cap)
{
    int num = s->num++;
    if (!(num & 255)) {
        ksnprintf(out, cap, A_STAGE "/%03x", num >> 8);
        int rc = vfs_mkdir_p(out, 0755);
        if (rc) return rc;
    }
    stage_path(num, out, cap);
    return num;
}

static const char *who_name(struct stg *s, int who)
{
    return who >= 0 ? s->iv[who].h.name : who <= NEWP(0) && NEWP(who) < s->n && s->v[NEWP(who)].p ? s->v[NEWP(who)].p->name : "another package";
}

static int list_has(const char *list, const char *name)
{
    const char *s = list ? list : "", *e = s + strlen(s);
    struct apk_dep d;
    while (apk_dep_next(&s, e, &d) == 1) if (slen_eq(d.name, d.nlen, name)) return 1;
    return 0;
}

/* may package a overwrite b's files? ("replaces") */
static int replaces(struct stg *s, int who, const char *name)
{
    if (who <= NEWP(0)) return list_has(s->v[NEWP(who)].repl, name);
    const struct apk_inst *x = &s->iv[who];
    for (const char *l = x->text, *e = x->text + x->len; l < e; l += strnlen(l, (size_t)(e - l)) + 1) {
        if (l[0] == 'F' && l[1] == ':') break;            /* the files: the head is over */
        if (l[0] == 'r' && l[1] == ':') return list_has(l + 2, name);
    }
    return 0;
}

static void rec_dir(struct xst *x, const char *name, size_t l)
{
    if (strlen(x->dir) == l && !memcmp(x->dir, name, l)) return;
    tb_add(&x->rec, "F:%.*s\n", (int)l, name);
    memcpy(x->dir, name, l);
    x->dir[l] = 0;
}

static int refuse(struct xst *x, int rc, const char *what)
{
    say("apk: %s %s %s %s (refused)", x->p->name, x->p->ver, what, x->path);
    words("%s wants to put a file where the catalog's programs may not, so nothing was installed.", x->p->name);
    return rc;
}

/* everything below dir is a file of what goes or changes, and nobody has it any more: the folder will be gone */
static int empties(struct stg *s, const char *dir, int depth)
{
    char *nms = 0, p[VFS_PATH_MAX];
    int cnt = upd_dir_names(dir, &nms), ok = cnt >= 0 && depth < 12;
    const char *n = nms;
    for (int i = 0; ok && i < cnt; i++, n += strlen(n) + 1) {
        struct vfs_stat st;
        if (strlen(dir) + strlen(n) + 2 > sizeof p) { ok = 0; break; }
        ksnprintf(p, sizeof p, "%s/%s", dir, n);
        if (vfs_lstat(p, &st)) continue;
        ok = S_ISDIR(st.mode) ? empties(s, p, depth + 1) : pt_find(&s->was, p) >= 0 && pt_find(&s->now, p) < 0 && !apk_owned(p);
    }
    kmfree(nms);
    return ok;
}

/* the staged file num has its sum: where does it go? */
static int place(struct xst *x, const struct apk_tent *e, const char *sum)
{
    struct stg *s = x->s;
    const char *name = x->path + 1, *slash = strrchr(name, '/');
    char cur[32] = "";
    struct vfs_stat st;
    int there = !vfs_lstat(x->path, &st), wi = pt_find(&s->was, x->path), rc;
    int etc = !strncmp(x->path, "/etc/", 5), drop = 0;
    if (there && S_ISDIR(st.mode) && empties(s, x->path, 0)) {        /* the old version had a folder there */
        tb_add(&s->late, "R\t%s\nM\t%x\t%s\n", x->path, x->num, x->path);
    } else if (there && S_ISDIR(st.mode)) {
        say("apk: %s %s: %s is a folder here (refused)", x->p->name, x->p->ver, x->path);
        words("A folder is where one of %s's files belongs, so nothing was changed.", x->p->name);
        return -EISDIR;
    } else if (there && etc) {
        const char *was = wi >= 0 ? s->was.sum[wi] : "";
        path_q1(x->path, cur);
        if (strcmp(cur, sum) && strcmp(cur, was)) {       /* the owner changed it: it stays */
            x->kept++;
            if (!strcmp(was, sum)) drop = 1;              /* and the package's own is the one from before */
            else {
                say("  kept your %s; %s %s's version is %s.apk-new", x->path, x->p->name, x->p->ver, x->path);
                tb_add(&s->jr, "M\t%x\t%s.apk-new\n", x->num, x->path);
            }
        } else tb_add(&s->jr, "M\t%x\t%s\n", x->num, x->path);
    } else if (there && wi < 0 && pt_find(&s->now, x->path) < 0 && (path_q1(x->path, cur), strcmp(cur, sum))) {
        say("  %s was there before and is nobody's: kept as %s.apk-save", x->path, x->path);      /* not from a package */
        tb_add(&s->jr, "M\t%x\t%s\t%s.apk-save\n", x->num, x->path, x->path);
    } else tb_add(&s->jr, "M\t%x\t%s\n", x->num, x->path);
    if (drop) { vfs_unlink(x->tmp); klog(KLOG_INFO, "apk: %s stays as it is (%s %s)", x->path, x->p->name, x->p->ver); }
    if (slash) {
        rec_dir(x, name, (size_t)(slash - name));
        tb_add(&x->rec, "R:%s\na:0:0:%o\nZ:%s\n", slash + 1, e->mode & 07777, sum);
    } else tb_add(&x->rec, "X:%s\n", name);               /* at / itself: not tracked */
    if ((rc = pt_set(&s->now, x->path, NEWP(x->k), drop ? -1 : x->num, 0))) return rc;
    return s->jr.err ? s->jr.err : x->rec.err;
}

/* the way to path: no file or link of this change may be used as a folder, and what is on the disk must be one, or go
 * (the old version had a file or a link where the new one has a folder) */
static int way_ok(struct xst *x)
{
    struct stg *s = x->s;
    char d[VFS_PATH_MAX];
    strlcpy(d, x->path, sizeof d);
    char *sl = strrchr(d, '/');
    if (!sl || sl == d) return 1;
    *sl = 0;
    if (!strcmp(d, x->par)) return 1;
    strlcpy(x->par, d, sizeof x->par);
    for (; sl != d; *sl = 0) {
        struct vfs_stat st;
        int i = pt_find(&s->now, d), w = pt_find(&s->was, d);
        if (i >= 0 && s->now.who[i] <= NEWP(0) && (vfs_stat(d, &st) || !S_ISDIR(st.mode))) { x->par[0] = 0; return 0; }
        if (w >= 0 && i < 0 && !apk_owned(d)) {
            if (s->was.num[w] != -3) tb_add(&s->jr, "D\t%s\n", d);
            s->was.num[w] = -3;
        } else if (!vfs_lstat(d, &st) && !S_ISDIR(st.mode) && (vfs_stat(d, &st) || !S_ISDIR(st.mode))) { x->par[0] = 0; return 0; }
        if (!(sl = strrchr(d, '/'))) break;
    }
    return 1;
}

static int s_ent(void *arg, const struct apk_tent *e)
{
    struct xst *x = arg;
    struct stg *s = x->s;
    char sum[32], real[VFS_PATH_MAX];
    int rc = 0, i;
    x->skip = 1;
    apath(e->name, x->path, sizeof x->path);
    if (!x->moved && strcmp(x->path + 1, e->name)) {
        say("  %s: its /bin files go to /usr/bin (DeviOS's /bin holds its own programs)", x->p->name);
        x->moved = 1;
    }
    if (e->type == '5') {
        if (!path_area(x->path)) return 0;                /* e.g. /tmp itself: DeviOS's */
        if (!path_safe(x->path)) return refuse(x, -EPERM, "has a folder DeviOS won't make:");
        rec_dir(x, x->path + 1, strlen(x->path + 1));
        int depth = 0;
        for (const char *q = x->path; *q; q++) depth += *q == '/';
        if (depth >= 2) tb_add(&s->tail, "P\t%o\t%s\n", e->mode ? e->mode & 07777 : 0755u, x->path);
        return 0;
    }
    if (!path_safe(x->path) || (e->type != '0' && e->type != '1' && e->type != '2') || !way_ok(x))
        return refuse(x, -EPERM, "has a file DeviOS won't write:");
    if (real_path(x->path, real, sizeof real) || !path_area(real)) return refuse(x, -EPERM, "would write through a link:");
    i = pt_find(&s->now, x->path);
    int dvs = apk_owned(x->path) || (dv_state == 2 && i < 0 && pt_find(&s->was, x->path) < 0 && !path_q1(x->path, sum));
    char dv[VFS_PATH_MAX], side[VFS_PATH_MAX];
    int si = -1;
    if (side_of(x->path, dvs, dv, side, sizeof side) &&   /* DeviOS has this command: Alpine's goes beside it */
        ((si = pt_find(&s->now, side)) < 0 || s->now.who[si] == NEWP(x->k))) {      /* unless another package's is there */
        klog(KLOG_INFO, "apk: DeviOS's %s stays; %s %s's is %s", dv, x->p->name, x->p->ver, side);
        tb_add(&x->rec, "X:%s\n", dv + 1);               /* when DeviOS's goes, the package comes again to the real path */
        x->side++;
        strlcpy(x->path, side, sizeof x->path);
        if (!way_ok(x)) return refuse(x, -EPERM, "has a file DeviOS won't write:");
        if (real_path(x->path, real, sizeof real) || !path_area(real)) return refuse(x, -EPERM, "would write through a link:");
        i = pt_find(&s->now, x->path);
    } else if (dvs) {
        klog(KLOG_NOTICE, "apk: kept DeviOS's %s (%s %s skips it)", x->path, x->p->name, x->p->ver);
        tb_add(&x->rec, "X:%s\n", x->path + 1);
        x->skipped++;
        return x->rec.err;
    }
    if (i >= 0 && s->now.who[i] != NEWP(x->k)) {          /* another package has it */
        int o = s->now.who[i];
        const char *by = who_name(s, o);
        if (replaces(s, NEWP(x->k), by)) {}               /* this one takes it over */
        else if (replaces(s, o, x->p->name)) return 0;    /* that one keeps it */
        else {
            say("apk: %s %s would overwrite %s, which %s owns (refused)", x->p->name, x->p->ver, x->path, by);
            words("%s brings a file that belongs to %s, so nothing was changed.", x->p->name, by);
            return -EEXIST;
        }
    }
    if ((x->num = stage_new(s, x->tmp, sizeof x->tmp)) < 0) return x->num;
    if (e->type == '2') {
        char tg[VFS_PATH_MAX];
        struct vfs_stat ls;
        const char *t = e->link;
        if (x->side && !strncmp(x->path, A_SIDE "/", sizeof A_SIDE)) { side_target(e, tg, sizeof tg); t = tg; }   /* from A_SIDE */
        else if (!strncmp(t, "/bin/", 5) && vfs_lstat(t, &ls)) { apath(t, tg, sizeof tg); t = tg; }    /* to a moved file */
        q1(t, strlen(t), sum);
        rc = vfs_symlink(t, x->tmp);
    } else if (e->type == '1') {                          /* a hard link: a copy of the file */
        char from[VFS_PATH_MAX], fdv[VFS_PATH_MAX], fside[VFS_PATH_MAX];
        apath(e->link, from, sizeof from);
        if (x->side && side_of(from, apk_owned(from), fdv, fside, sizeof fside) && (i = pt_find(&s->now, fside)) >= 0 &&
            s->now.who[i] == NEWP(x->k))
            strlcpy(from, fside, sizeof from);            /* its file went to A_SIDE */
        i = pt_find(&s->now, from);
        if (i >= 0 && s->now.num[i] >= 0) stage_path(s->now.num[i], from, sizeof from);
        rc = upd_copy_hashed(from, x->tmp, real, 0);      /* real: room for its SHA-256, not used */
        if (!rc) rc = vfs_chmod(x->tmp, e->mode ? e->mode & 07777 : 0644);
        if (!rc) rc = path_q1(x->tmp, sum);
    } else {
        x->f = vfs_open(x->tmp, O_WRONLY | O_CREAT | O_TRUNC, e->mode ? e->mode & 07777 : 0644, &rc);
        if (!x->f) { say("apk: %s: can't write %s (%s)", x->p->name, x->path, kstrerror(rc)); return rc ? rc : -EIO; }
        crypto_sha1_desc.init(&x->h);
        x->skip = 0;
        return 0;
    }
    if (rc) { say("apk: %s: can't write %s (%s)", x->p->name, x->path, kstrerror(rc)); return rc; }
    return place(x, e, sum);
}

static int s_data(void *arg, const uint8_t *p, size_t n)
{
    struct xst *x = arg;
    x->s->done += n;
    apk_progress(APK_PH_UNPACK, x->s->done, x->s->total, x->p->name);
    if (x->skip || !x->f) return 0;
    crypto_sha1_desc.update(&x->h, p, n);
    while (n) {
        ssize_t w = vfs_write(x->f, p, n);
        if (w <= 0) { say("apk: %s: can't write %s (%s)", x->p->name, x->path, kstrerror(w ? (int)w : -ENOSPC)); return w ? (int)w : -ENOSPC; }
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

/* htop, vim: "Terminal=true".  DeviOS's session starts what Exec= says and does not know that word, so a click in Start would
 * show nothing: the entry gets the Terminal around its command here.  Files that were clicked are not handed on (their names
 * would be read by a shell).  A command that is not plain words stays as it is */
static int in_terminal(struct xst *x, char *sum)
{
    static const char dir[] = "/usr/share/applications/";
    const char *n = x->path + sizeof dir - 1;
    size_t l = strlen(x->path), len = 0;
    struct tb b;
    void *d = 0;
    int rc = 0, plain = 1, cmds = 0;
    if (strncmp(x->path, dir, sizeof dir - 1) || strchr(n, '/') || l < sizeof dir + 8 || strcmp(x->path + l - 8, ".desktop")) return 0;
    if (vfs_read_all(x->tmp, &d, &len, 65536) || !strstr(d, "\nTerminal=true")) { kmfree(d); return 0; }
    memset(&b, 0, sizeof b);
    for (const char *s = d, *e; *s && plain; s = *e ? e + 1 : e) {
        for (e = s; *e && *e != '\n'; e++) ;
        if (!strncmp(s, "Terminal=", 9)) tb_add(&b, "Terminal=false\n");
        else if (!strncmp(s, "Exec=", 5)) {
            char c[200];
            size_t o = 0;
            for (const char *q = s + 5; q < e && *q != '\r' && plain; q++) {
                plain = !strchr("\\'`$;|&<>", *q) && o + 3 < sizeof c;
                if (*q == '%' && q[1] != '%') { q += q + 1 < e; continue; }        /* %F: the files */
                if (*q == '%') { c[o++] = '%'; q++; }
                c[o++] = *q == '"' ? '\'' : *q;
            }
            while (o && c[o - 1] == ' ') o--;
            c[o] = 0;
            tb_add(&b, "Exec=/usr/bin/dv-term -e \"%s\"\n", c);
            cmds++;
        } else tb_add(&b, "%.*s\n", (int)(e - s), s);
    }
    kmfree(d);
    if (plain && cmds && !b.err && !(rc = vfs_write_all(x->tmp, b.s, b.n))) {
        klog(KLOG_INFO, "apk: %s opens in the Terminal from Start", x->p->name);
        rc = path_q1(x->tmp, sum);
    }
    kmfree(b.s);
    return rc;
}

static int s_end(void *arg, const struct apk_tent *e)
{
    struct xst *x = arg;
    uint8_t h[20];
    char sum[32];
    int rc;
    if (x->skip || !x->f) return 0;
    rc = vfs_close(x->f);
    x->f = 0;
    x->skip = 1;
    crypto_sha1_desc.final(&x->h, h);
    q1_digest(h, sum);
    if (!rc) rc = in_terminal(x, sum);
    if (!rc) rc = vfs_chmod(x->tmp, e->mode ? e->mode & 07777 : 0644);
    if (rc) { say("apk: %s: can't write %s (%s)", x->p->name, x->path, kstrerror(rc)); return rc; }
    return place(x, e, sum);
}

/* a small file of ours (a record, the world) into the change */
static int stage_text(struct stg *s, const char *d, size_t n, const char *to)
{
    char p[VFS_PATH_MAX];
    int num = stage_new(s, p, sizeof p);
    if (num < 0) return num;
    int rc = vfs_write_all(p, d, n);
    if (!rc) tb_add(&s->jr, "M\t%x\t%s\n", num, to);
    return rc ? rc : s->jr.err;
}

static int stage_pkg(struct stg *s, int k)
{
    struct apk_chg *c = &s->v[k];
    const struct apk_pkg *p = c->p;
    char path[VFS_PATH_MAX], hex[65];
    uint8_t h[32], *b;
    struct apk_tars ts;
    struct frd r;
    struct xst *x = kzalloc(sizeof *x);
    int rc = 0;
    if (!x) return -ENOMEM;
    memset(&ts, 0, sizeof ts);
    memset(&r, 0, sizeof r);
    x->s = s;
    x->k = k;
    x->p = p;
    tb_add(&x->rec, "C:%s\nP:%s\nV:%s\nA:%s\nS:%llu\nI:%llu\nT:%s\nU:%s\nL:%s\no:%s\nm:%s\nt:%llu\nc:%s\n", p->csum, p->name,
           p->ver, p->arch, (unsigned long long)p->size, (unsigned long long)p->isize, p->desc, p->url, p->lic, p->origin,
           p->maint, (unsigned long long)p->btime, p->commit);
    if (p->deps[0]) tb_add(&x->rec, "D:%s\n", p->deps);
    if (p->prov[0]) tb_add(&x->rec, "p:%s\n", p->prov);
    if (p->iif[0]) tb_add(&x->rec, "i:%s\n", p->iif);
    if (c->repl && c->repl[0]) tb_add(&x->rec, "r:%s\n", c->repl);
    cache_path(p, path, sizeof path);
    say("Installing %s %s", p->name, p->ver);
    r.f = vfs_open(path, O_RDONLY, 0, &rc);
    if (!r.f) { kmfree(x->rec.s); kmfree(x); return rc ? rc : -EIO; }
    r.off = c->data_off;
    r.end = p->size;
    crypto_sha256_desc.init(&r.h);
    if (!(rc = apk_tars_init(&ts))) {
        ts.ent = s_ent; ts.data = s_data; ts.end = s_end; ts.arg = x;
        rc = apk_gunzip(frd_read, &r, apk_tars_feed, &ts, 0);
    }
    if (x->f) { vfs_close(x->f); x->f = 0; }
    if (!rc && (b = kmalloc(65536)) != 0) {               /* the sum covers the member to its end */
        long g;
        while ((g = frd_read(&r, b, 65536)) > 0) {}
        if (g < 0) rc = (int)g;
        kmfree(b);
    }
    if (!rc) {
        crypto_sha256_desc.final(&r.h, h);
        upd_hex32(h, hex);
        if (strcmp(hex, c->hash)) {                       /* it was right a moment ago */
            say("apk: %s %s changed on the disk after it was checked", p->name, p->ver);
            vfs_unlink(path);
            rc = -EIO;
        }
    }
    vfs_close(r.f);
    apk_tars_free(&ts);
    if (!rc) rc = x->rec.err ? x->rec.err : s->jr.err ? s->jr.err : s->late.err ? s->late.err : s->tail.err;
    if (!rc) {
        ksnprintf(path, sizeof path, A_INST "/%s", p->name);
        rc = stage_text(s, x->rec.s, x->rec.n, path);
        if (x->skipped) say("  %s: %d of its files are DeviOS's own and were kept", p->name, x->skipped);
        if (x->side) say("  %s: DeviOS has %d of its commands too; Alpine's are in " A_SIDE, p->name, x->side);
    }
    kmfree(x->rec.s);
    kmfree(x);
    return rc;
}

/* ---------------------------------------------------------------- what goes */
struct was_arg { struct stg *s; int i; };
static int was_cb(void *arg, int kind, const char *path, const char *sum)
{
    struct was_arg *a = arg;
    return kind == 'R' ? pt_set(&a->s->was, path, a->i, -1, sum) : 0;
}
static int now_cb(void *arg, int kind, const char *path, const char *sum)
{
    struct was_arg *a = arg;
    (void)sum;
    return kind == 'R' || kind == 'F' ? pt_set(&a->s->now, path, a->i, -1, 0) : 0;
}

struct gone_arg {
    struct stg *s;
    struct apk_chg *c;
    struct ptab dirs;
    struct tb lib;                                /* the libraries that stay (c->oldlibs) */
    char dir[VFS_PATH_MAX];
    int kept;
};

static int is_lib(const char *path)
{
    const char *n = strrchr(path, '/'), *so = n ? strstr(n, ".so") : 0;
    return so && (!so[3] || so[3] == '.') && (!strncmp(path, "/usr/lib/", 9) || !strncmp(path, "/lib/", 5));
}

static int gone_cb(void *arg, int kind, const char *path, const char *sum)
{
    struct gone_arg *a = arg;
    struct stg *s = a->s;
    char cur[32];
    if (kind == 'F') {
        int depth = 0;
        for (const char *q = path; *q; q++) depth += *q == '/';
        if (depth < 3 || pt_find(&s->now, path) >= 0) return 0;         /* never /usr/lib, /etc ... themselves */
        return pt_set(&a->dirs, path, 0, -1, 0);
    }
    if (kind != 'R') return 0;
    if (pt_find(&s->now, path) >= 0) return 0;            /* the new version has it, or another package */
    if (apk_owned(path)) { klog(KLOG_NOTICE, "apk: %s is DeviOS's now and stays (%s)", path, a->c->old->h.name); return 0; }
    if (a->c->oldlibs && is_lib(path)) {
        const char *sl = strrchr(path, '/');
        if (strlen(a->dir) != (size_t)(sl - path - 1) || strncmp(a->dir, path + 1, (size_t)(sl - path - 1))) {
            strlcpy(a->dir, path + 1, sizeof a->dir);
            a->dir[sl - path - 1] = 0;
            tb_add(&a->lib, "F:%s\n", a->dir);
        }
        tb_add(&a->lib, "R:%s\na:0:0:755\nZ:%s\n", sl + 1, sum);
        return a->lib.err;
    }
    if (!strncmp(path, "/etc/", 5) && sum[0]) {
        if (!path_q1(path, cur) && strcmp(cur, sum)) {    /* the owner's settings: they stay where they are */
            klog(KLOG_NOTICE, "apk: kept a changed settings file of %s", a->c->old->h.name);
            a->kept++;
            return 0;
        }
        tb_add(&s->jr, "D\t%s.apk-new\n", path);
    }
    tb_add(&s->jr, "D\t%s\n", path);
    return s->jr.err;
}

static int gone(struct stg *s, struct apk_chg *c, struct ptab *dirs)
{
    struct gone_arg a;
    char to[VFS_PATH_MAX];
    memset(&a, 0, sizeof a);
    a.s = s;
    a.c = c;
    a.dirs = *dirs;
    int rc = apk_inst_files(c->old, gone_cb, &a);
    *dirs = a.dirs;
    if (!rc && a.kept) say("  %s: %d settings files you changed stay", c->old->h.name, a.kept);
    if (!rc && a.lib.n) {                                 /* a package of its own, until nothing needs it */
        const struct apk_pkg *o = &c->old->h;
        struct tb t;
        memset(&t, 0, sizeof t);
        tb_add(&t, "P:%s@%s\nV:%s\nA:%s\nS:0\nI:0\nT:%s (kept for programs that need the older version)\no:%s\n", o->name, o->ver,
               o->ver, o->arch, o->desc, o->origin);
        if (o->deps[0]) tb_add(&t, "D:%s\n", o->deps);
        char *pv = kstrdup("");
        const char *ps = o->prov, *pe = ps + strlen(ps);
        struct apk_dep d;
        size_t cap = strlen(ps) + 2;
        kmfree(pv);
        pv = kzalloc(cap);
        while (pv && apk_dep_next(&ps, pe, &d) == 1) {    /* only its libraries: not its name, not its commands */
            if (d.nlen < 4 || memcmp(d.name, "so:", 3)) continue;
            size_t l = strlen(pv);
            ksnprintf(pv + l, cap - l, "%s%.*s%s%.*s", l ? " " : "", (int)d.nlen, d.name, d.ver ? "=" : "", (int)d.vlen,
                      d.ver ? d.ver : "");
        }
        if (pv && pv[0]) tb_add(&t, "p:%s\n", pv);
        kmfree(pv);
        tb_add(&t, "%s", a.lib.s);
        ksnprintf(to, sizeof to, A_INST "/%s@%s", o->name, o->ver);
        rc = t.err ? t.err : stage_text(s, t.s, t.n, to);
        say("  %s %s stays beside the new version: a program needs it", o->name, o->ver);
        kmfree(t.s);
    }
    if (!rc && !c->p) {
        ksnprintf(to, sizeof to, A_INST "/%s", c->old->h.name);
        tb_add(&s->jr, "D\t%s\n", to);
        rc = s->jr.err;
    }
    kmfree(a.lib.s);
    return rc;
}

static int deeper(const void *a, const void *b)
{
    int d = (int)strlen(*(char *const *)b) - (int)strlen(*(char *const *)a);
    return d ? d : strcmp(*(char *const *)a, *(char *const *)b);
}

/* ================================================================ the journal */
/* an error that may be over the next time (the disk); anything else is no reason to try for ever */
static int may_pass(int rc) { return rc == -EIO || rc == -EROFS || rc == -ENOSPC || rc == -ENOMEM || rc == -EPERM || rc == -EACCES || rc == -EBUSY; }

/* the folder is on another disk (somebody mounted one there): beside its name first, then the name */
static int across(const char *from, const char *to, uint32_t mode)
{
    char t[VFS_PATH_MAX], x[VFS_PATH_MAX];
    int rc;
    if (strlen(to) + 9 > sizeof t) return -ENAMETOOLONG;
    ksnprintf(t, sizeof t, "%s.apk-tmp", to);
    vfs_unlink(t);
    if (S_ISLNK(mode)) rc = readlink_(from, x, sizeof x) > 0 ? vfs_symlink(x, t) : -EIO;
    else if (!(rc = upd_copy_hashed(from, t, x, 0))) rc = vfs_chmod(t, mode & 07777);
    if (!rc) { vfs_sync(); rc = vfs_rename(t, to); }
    vfs_unlink(rc ? t : from);
    return rc;
}

/* every line, from the first (each can be done again).  text is cut up.  0, or the first error worth another try */
static int jr_run(char *text, size_t n)
{
    int rc = 0, line = 0, lines = 0;
    for (size_t i = 0; i < n; i++) lines += text[i] == '\n';
    for (char *l = text, *end = text + n; l < end; line++) {
        char *e = memchr(l, '\n', (size_t)(end - l)), *f[4] = { "", "", "", "" };
        int nf = 0, r = 0;
        if (!e) break;
        *e = 0;
        if (l[0] != 'L')                                  /* a log line has no fields */
            for (char *q = l; q && nf < 4; ) {
                f[nf++] = q;
                q = strchr(q, '\t');
                if (q) *q++ = 0;
            }
        if (!(line & 15)) { apk_progress(APK_PH_PUT, (uint64_t)line, (uint64_t)lines, 0); task_yield(); }
        if (l[0] == 'M' && nf >= 3) {
            char from[VFS_PATH_MAX];
            struct vfs_stat st, was;
            stage_path((int)kstrtoul(f[1], 0, 16), from, sizeof from);
            if (!vfs_lstat(from, &st)) {                  /* gone: this line was done */
                int own = apk_owned(f[2]);                /* a DeviOS update in between took the place */
                if (own) { klog(KLOG_NOTICE, "apk: %s is DeviOS's now and stays", f[2]); vfs_unlink(from); }
                else {
                    r = upd_mkparent(f[2]);
                    if (!r && nf > 3 && !vfs_lstat(f[2], &was)) r = vfs_rename(f[2], f[3]);
                    if (!r) r = vfs_rename(from, f[2]);
                    if (r == -EXDEV) r = across(from, f[2], st.mode);
                    if (r) klog(KLOG_ERR, "apk: can't put %s in place (%s)", f[2], kstrerror(r));
                }
            }
        } else if (l[0] == 'D' && nf >= 2) {
            if (!apk_owned(f[1])) {
                r = vfs_unlink(f[1]);
                if (r == -ENOENT || r == -EISDIR || r == -ENOTDIR) r = 0;
            }
        } else if (l[0] == 'R' && nf >= 2) vfs_rmdir(f[1]);       /* only when it is empty */
        else if (l[0] == 'P' && nf >= 3) {
            struct vfs_stat st;
            if (vfs_lstat(f[2], &st)) vfs_mkdir_p(f[2], (uint32_t)kstrtoul(f[1], 0, 8));
        }
        if (r && may_pass(r) && !rc) rc = r;
        l = e + 1;
    }
    return rc;
}

static void jr_logs(const char *text, size_t n)
{
    for (const char *l = text, *end = text + n; l < end; ) {
        const char *e = memchr(l, '\n', (size_t)(end - l));
        if (!e) break;
        if (l[0] == 'L' && l[1] == '\t') klog(KLOG_NOTICE, "%.*s", (int)(e - l - 2), l + 2);
        l = e + 1;
    }
}

/* the journal is on the disk: do it, and take it away when all of it is done */
static int jr_finish(char *text, size_t n)
{
    char *copy = kmalloc(n + 1);
    if (!copy) return -ENOMEM;
    memcpy(copy, text, n);
    copy[n] = 0;
    int rc = apk_owns_load();
    if (!rc) rc = jr_run(copy, n);
    kmfree(copy);
    vfs_sync();
    if (rc) {
        klog(KLOG_ERR, "apk: the change could not be finished (%s); it is tried again at the next start", kstrerror(rc));
        words("The disk had a problem while it was put in place. DeviOS finishes it at the next start.");
        return rc;
    }
    jr_logs(text, n);
    if ((rc = vfs_unlink(A_JOURNAL))) return rc;
    vfs_sync();
    upd_rm_tree(A_STAGE);
    return 0;
}

int apk_put_pending(void)
{
    struct vfs_stat st;
    return !vfs_stat(A_JOURNAL, &st);
}

int apk_put_recover(void)
{
    struct vfs_stat st;
    void *d = 0;
    size_t n = 0;
    int rc;
    if (!apk_put_pending()) {
        if (!vfs_lstat(A_STAGE, &st)) {
            klog(KLOG_NOTICE, "apk: what a change that was cut off left behind is thrown away; the programs are whole");
            vfs_unlink(A_JOURNAL ".tmp");
            upd_rm_tree(A_STAGE);
        }
        return 0;
    }
    if ((rc = vfs_read_all(A_JOURNAL, &d, &n, 64u << 20))) return rc;
    if (n < 4 || memcmp((char *)d + n - 4, "end\n", 4)) {         /* never: it got its name when it was whole */
        klog(KLOG_ERR, "apk: the journal of a change is not whole; it is thrown away");
        vfs_unlink(A_JOURNAL);
        upd_rm_tree(A_STAGE);
        kmfree(d);
        return 0;
    }
    klog(KLOG_NOTICE, "apk: finishing a change that was cut off");
    rc = jr_finish(d, n);
    if (!rc) {
        klog(KLOG_NOTICE, "apk: finished it");
        session_apps_changed();
    }
    kmfree(d);
    return rc;
}

void apk_chg_free(struct apk_chg *v, int n)
{
    for (int i = 0; i < n; i++) kmfree(v[i].repl);
    kmfree(v);
}

int apk_put(struct apk_chg *v, int n, struct apk_inst *iv, int in, const char *world, size_t wlen)
{
    struct stg *s = kzalloc(sizeof *s);
    struct ptab dirs;
    uint8_t *chg = kzalloc((size_t)in + 1);
    int rc = s && chg ? 0 : -ENOMEM;
    char path[VFS_PATH_MAX];
    memset(&dirs, 0, sizeof dirs);
    if (rc) goto out;
    s->v = v;
    s->n = n;
    s->iv = iv;
    s->in = in;
    if (apk_put_pending()) { rc = -EBUSY; goto out; }     /* the caller finished an older one before it looked at iv */
    if ((rc = apk_owns_load())) goto out;
    upd_rm_tree(A_STAGE);
    if ((rc = vfs_mkdir_p(A_STAGE, 0755)) || (rc = vfs_mkdir_p(A_INST, 0755))) goto out;
    for (int k = 0; k < n; k++) {
        if (v[k].old) chg[v[k].old - iv] = 1;
        if (v[k].p) s->total += v[k].p->isize;
    }
    for (int i = 0; i < in && !rc; i++) {
        struct was_arg a = { s, i };
        rc = apk_inst_files(&iv[i], chg[i] ? was_cb : now_cb, &a);
    }
    for (int k = 0; k < n && !rc; k++) if (v[k].p) rc = stage_pkg(s, k);
    if (!rc) rc = stage_text(s, world, wlen, A_WORLD);
    for (int k = 0; k < n && !rc; k++) if (v[k].old) rc = gone(s, &v[k], &dirs);
    if (!rc && dirs.n) {                                  /* the emptied folders, deepest first */
        int side = pt_find(&dirs, A_SIDE) >= 0;          /* (before the sort: it leaves the table's index behind) */
        kqsort(dirs.path, (size_t)dirs.n, sizeof *dirs.path, deeper);
        for (int i = 0; i < dirs.n; i++) tb_add(&s->jr, "R\t%s\n", dirs.path[i]);
        if (side) tb_add(&s->jr, "R\t" A_SIDE_TOP "\n");                               /* and its folder, when that is empty too */
    }
    if (!rc && s->late.n) tb_add(&s->jr, "%s", s->late.s);
    if (!rc && s->tail.n) tb_add(&s->jr, "%s", s->tail.s);
    for (int k = 0; k < n && !rc; k++) {
        const char *nm = v[k].p ? v[k].p->name : v[k].old->h.name;
        if (!v[k].p) tb_add(&s->jr, "L\tapk: del %s %s\n", nm, v[k].old->h.ver);
        else if (v[k].old && strcmp(v[k].old->h.ver, v[k].p->ver))
            tb_add(&s->jr, "L\tapk: upgrade %s %s -> %s\n", nm, v[k].old->h.ver, v[k].p->ver);
        else tb_add(&s->jr, "L\tapk: add %s %s\n", nm, v[k].p->ver);
    }
    tb_add(&s->jr, "end\n");
    if (!rc) rc = s->jr.err;
    if (!rc && apk_cancelled()) rc = -ECANCELED;
    if (!rc) {
        struct vfs_statfs fs;
        if (!vfs_statfs(A_ROOT, &fs) && fs.bavail * fs.bsize < (4u << 20)) rc = -ENOSPC;
    }
    /* everything new is on the disk; then the journal; then its name: from there on the change is made */
    if (!rc) rc = apk_after_note(s->jr.s, s->jr.n);
    if (!rc) { vfs_sync(); rc = vfs_write_all(A_JOURNAL ".tmp", s->jr.s, s->jr.n); }
    if (!rc) { vfs_sync(); rc = vfs_rename(A_JOURNAL ".tmp", A_JOURNAL); }
    if (rc) {
        vfs_unlink(A_JOURNAL ".tmp");
        upd_rm_tree(A_STAGE);
        goto out;
    }
    vfs_sync();
    rc = jr_finish(s->jr.s, s->jr.n);
    for (int k = 0; k < n && !rc; k++)                    /* the cache keeps nothing that is installed */
        if (v[k].p) { cache_path(v[k].p, path, sizeof path); vfs_unlink(path); }
out:
    if (s) {
        pt_free(&s->now);
        pt_free(&s->was);
        kmfree(s->jr.s);
        kmfree(s->late.s);
        kmfree(s->tail.s);
    }
    pt_free(&dirs);
    kmfree(s);
    kmfree(chg);
    return rc;
}
