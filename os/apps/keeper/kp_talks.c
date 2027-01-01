/* kp_talks.c -- DeviBuilder's talks belong to the account (kp_int.h).  The window, every version of it, keeps them where it always did, in KP_TALKS
 * (/var/lib/devios/session/devibuilder, behind the fence its data folder); the keeper keeps the account's own copy beside the account's other files,
 * HOME/.local/share/devios/devibuilder, which a new install that takes the homes along takes too, and which Recovery's "reset the session" leaves.
 *
 *   before the window starts (talks_in): the talks of the account that used DeviBuilder here last go to that account's copy first (KP_TALKS/.account
 *     names it), then this account's copy comes in, what is newer each way; the first time (no .account yet) this account takes what is there.
 *   while it runs, every two minutes, and when it ends (talks_out): what changed goes to the account's copy.
 * A file is only ever written over with a newer one, and a talk that became shorter (fewer messages: a New session, a changed DeviBuilder built
 * That kept less) is first kept as one more old session, old-TALK-STAMP.state, in both places: the window's session list shows it.
 * Nothing here is read for its words: only sizes, times, hashes and how many "msg=" lines there are.  The log says counts.
 *
 * A talk the window renamed or deleted (a session put aside, opened again, deleted, a project's talks to the trash:) would come back from the
 * account's copy at the next start, as a file that the window's folder lacks.  So the window names each such file in KP_TALKS/.gone, a line each; before
 * every carrying the account's copy of each goes to its own .trash (HOME/.local/share/devios/devibuilder/.trash/NAME.TIME), kept 7 days.  Nothing else
 * is taken from that list: a plain name of the talks, nothing below or beside them. */
#include "kp_int.h"
#include "tls.h"                                             /* sha256_* */

#define T_MAX     2000                                       /* files a folder may have that are carried (each session is one) */
#define T_EVERY   120000                                     /* ms between two talks_out while it runs */

static char mine[200];                                       /* the account's copy; "" none (no home, or the Help chat) */
static char home[160];

static int acct_dir(void)
{
    const char *h = dv_getenv("HOME");
    mine[0] = home[0] = 0;
    if (kp_chat || !h || h[0] != '/' || !h[1] || strlen(h) >= sizeof home || strstr(h, "/..")) return 0;
    strlcpy(home, h, sizeof home);
    ksnprintf(mine, sizeof mine, "%s/.local/share/devios/devibuilder", h);
    return 1;
}

static int carried(const char *name)                         /* a file of the talks: not ours (dot files), not a folder's */
{
    size_t n = strlen(name);
    return name[0] != '.' && n > 0 && n <= 120 && !strstr(name, ".new");
}

static int read_file(const char *p, char **d, size_t *n) { *d = 0; *n = 0; return vfs_read_all(p, (void **)d, n, 256u << 20); }
static int write_file(const char *path, const char *d, size_t n)                    /* whole or not at all */
{
    char t[300];
    ksnprintf(t, sizeof t, "%s.new", path);
    dv_unlink(t);
    int fd = dv_open(t, DV_O_WRONLY | DV_O_CREAT | DV_O_TRUNC | DV_O_CLOEXEC | O_NOFOLLOW, 0600), r = 0;
    if (fd < 0) return fd;
    for (size_t o = 0; o < n && !r; ) { long w = dv_write(fd, d + o, n - o); if (w > 0) o += (size_t)w; else if (w != -EINTR) r = w ? (int)w : -EIO; }
    long s = dv_syscall(74, fd, 0, 0, 0, 0, 0);              /* fsync */
    dv_close(fd);
    if (!r && s < 0) r = (int)s;
    if (!r) r = dv_rename(t, path);
    if (r) dv_unlink(t);
    return r;
}
static int msgs_in(const char *d, size_t n)                  /* how many messages a state has */
{
    int c = n >= 4 && !memcmp(d, "msg=", 4);
    for (size_t i = 0; i + 5 <= n; i++) if (d[i] == '\n' && !memcmp(d + i + 1, "msg=", 4)) c++;
    return c;
}
static void hash(const char *d, size_t n, uint8_t o[32]) { struct sha256_ctx c; sha256_init(&c); sha256_update(&c, d, n); sha256_final(&c, o); }

/* an old session of this talk with exactly these bytes is there, or one made after `since` (the window put the talk aside itself: New session) */
static int same_kept(const char *dir, const char *base, const char *d, size_t n, int64_t since)
{
    char p[400], pre[160];
    struct vfs_dirent de;
    int err = 0, is = 0;
    uint8_t h[32], g[32];
    hash(d, n, h);
    ksnprintf(pre, sizeof pre, "old-%s-", base);
    vfs_file *f = vfs_open(dir, 0200000, 0, &err);
    while (f && !is && vfs_readdir(f, &de) > 0) {
        struct vfs_stat st;
        char *e;
        size_t en;
        if (strncmp(de.name, pre, strlen(pre))) continue;
        ksnprintf(p, sizeof p, "%s/%s", dir, de.name);
        if (vfs_stat(p, &st)) continue;
        if (st.mtime >= since) { is = 1; break; }
        if (st.size != n || read_file(p, &e, &en)) continue;
        hash(e ? e : "", en, g);
        is = !memcmp(h, g, 32);
        kmfree(e);
    }
    if (f) vfs_close(f);
    return is;
}

static void keep_old(const char *name, const char *d, size_t n, int64_t when, const char *a, const char *b)   /* a talk that gets shorter: kept as an old session */
{
    char base[128], p[400], s[20];
    struct clock_tm t;
    size_t l = strlen(name) - 6;                             /* without ".state" */
    if (l >= sizeof base || !strncmp(name, "old-", 4)) return;
    memcpy(base, name, l);
    base[l] = 0;
    if (same_kept(a, base, d, n, when) || same_kept(b, base, d, n, when)) return;
    clock_localtime(clock_time(), &t);
    ksnprintf(s, sizeof s, "%04d%02d%02d%02d%02d%02d", t.year, t.mon, t.mday, t.hour, t.min, t.sec);
    for (int k = 0; k < 2; k++) {
        ksnprintf(p, sizeof p, "%s/old-%s-%s.state", k ? b : a, base, s);
        write_file(p, d, n);
    }
    klog(KLOG_INFO, TAG ": a talk got shorter: the longer one (%d messages) is kept as an old session", msgs_in(d, n));
}

/* every file of `from` that `to` lacks, or has older and different, into `to`; 0 or how many.  since: files not changed after it are passed over */
static int sync(const char *from, const char *to, int64_t since, int strict)
{
    char a[400], b[400];
    struct vfs_dirent de;
    int err = 0, n = 0, files = 0;
    vfs_file *f = vfs_open(from, 0200000, 0, &err);
    if (!f) return 0;
    vfs_mkdir_p(to, 0700);
    while (files < T_MAX && vfs_readdir(f, &de) > 0) {
        struct vfs_stat sa, sb;
        if (!carried(de.name)) continue;
        ksnprintf(a, sizeof a, "%s/%s", from, de.name);
        ksnprintf(b, sizeof b, "%s/%s", to, de.name);
        if (vfs_lstat(a, &sa) || !S_ISREG(sa.mode)) continue;
        files++;
        int there = !vfs_lstat(b, &sb) && S_ISREG(sb.mode);
        if (there && sa.mtime < since) continue;
        if (there && (strict ? sb.mtime >= sa.mtime : sb.mtime > sa.mtime)) continue;   /* the other one is newer: it goes the other way (strict: only a newer one comes) */
        if (there && sb.size == sa.size && sb.mtime == sa.mtime) continue;
        char *da, *db = 0;
        size_t na, nb = 0;
        if (read_file(a, &da, &na)) continue;
        if (there && !read_file(b, &db, &nb) && nb == na && (!na || !memcmp(da, db, na))) { kmfree(da); kmfree(db); continue; }
        size_t l = strlen(de.name);
        if (there && db && l > 6 && !strcmp(de.name + l - 6, ".state") && msgs_in(da ? da : "", na) < msgs_in(db, nb)) keep_old(de.name, db, nb, sb.mtime, from, to);
        if (!write_file(b, da ? da : "", na)) n++;
        kmfree(da);
        kmfree(db);
    }
    vfs_close(f);
    return n;
}

static void clear_work(void)                                 /* the talks of the account before: they are in its copy now */
{
    char p[400];
    struct vfs_dirent de;
    int err = 0;
    vfs_file *f = vfs_open(KP_TALKS, 0200000, 0, &err);
    while (f && vfs_readdir(f, &de) > 0) {
        struct vfs_stat st;
        ksnprintf(p, sizeof p, KP_TALKS "/%s", de.name);
        if (carried(de.name) && !vfs_lstat(p, &st) && S_ISREG(st.mode)) dv_unlink(p);
    }
    if (f) vfs_close(f);
}

static int has_talks(const char *dir)                        /* a state with a message in it */
{
    char p[400], *d;
    size_t n;
    struct vfs_dirent de;
    int err = 0, is = 0;
    vfs_file *f = vfs_open(dir, 0200000, 0, &err);
    while (f && !is && vfs_readdir(f, &de) > 0) {
        size_t l = strlen(de.name);
        if (l <= 6 || strcmp(de.name + l - 6, ".state") || !carried(de.name)) continue;
        ksnprintf(p, sizeof p, "%s/%s", dir, de.name);
        if (!read_file(p, &d, &n) && d) { is = msgs_in(d, n) > 0; kmfree(d); }
    }
    if (f) vfs_close(f);
    return is;
}

/* The very first start of a new install, with no talks at all: those of a DeviOS on another drive that this one shows under /media (the test PC went to a new
 * drive and its talks stayed on the old one), the account's copy there first, else that system's folder; newer only, nothing written there */
static int from_another_drive(void)
{
    char p[400], best[400] = "";
    struct vfs_dirent de;
    int err = 0;
    int64_t when = 0;
    if (has_talks(KP_TALKS) || has_talks(mine)) return 0;
    vfs_file *f = vfs_open("/media", 0200000, 0, &err);
    while (f && vfs_readdir(f, &de) > 0) {
        struct vfs_stat st;
        if (de.name[0] == '.' || strlen(de.name) > 64) continue;
        for (int k = 0; k < 2; k++) {
            if (k) ksnprintf(p, sizeof p, "/media/%s/var/lib/devios/session/devibuilder", de.name);
            else ksnprintf(p, sizeof p, "/media/%s%s/.local/share/devios/devibuilder", de.name, home);
            if (vfs_stat(p, &st) || !S_ISDIR(st.mode) || !has_talks(p)) continue;
            if (st.mtime > when) { when = st.mtime; strlcpy(best, p, sizeof best); }
            break;
        }
    }
    if (f) vfs_close(f);
    if (!best[0]) return 0;
    int n = sync(best, KP_TALKS, 0, 1);
    klog(KLOG_INFO, TAG ": no talks here yet: %d files taken over from the DeviOS on another drive", n);
    return n;
}

/* the files the window renamed or deleted: their copies in the account's folder go to its .trash (7 days), so that they do not come back */
#define GONE_DAYS 7
static void gone(const char *acct)                          /* acct: the account's copy that the list is about */
{
    char p[400], to[400], *d = 0;
    size_t n = 0;
    int moved = 0;
    if (!acct[0]) return;
    if (!dv_rename(KP_TALKS "/.gone", KP_TALKS "/.gone.taking") || !vfs_stat(KP_TALKS "/.gone.taking", &(struct vfs_stat){ 0 })) {
        if (!vfs_read_all(KP_TALKS "/.gone.taking", (void **)&d, &n, 256 * 1024) && d) {
            long long now = (long long)clock_time();
            ksnprintf(p, sizeof p, "%s/.trash", acct);
            vfs_mkdir_p(p, 0700);
            for (char *l = d, *e; l && l < d + n; l = e ? e + 1 : 0) {
                if ((e = memchr(l, '\n', (size_t)(d + n - l)))) *e = 0;
                struct vfs_stat st;
                if (!carried(l) || strchr(l, '/')) continue;
                ksnprintf(p, sizeof p, "%s/%s", acct, l);
                if (vfs_lstat(p, &st) || !S_ISREG(st.mode)) continue;
                ksnprintf(to, sizeof to, "%s/.trash/%s.%lld", acct, l, now);
                moved += !dv_rename(p, to);
            }
        }
        kmfree(d);
        dv_unlink(KP_TALKS "/.gone.taking");
    }
    /* what is older than GONE_DAYS leaves the trash for good */
    struct vfs_dirent de;
    int err = 0, old = 0;
    char names[32][200];
    ksnprintf(p, sizeof p, "%s/.trash", acct);
    vfs_file *f = vfs_open(p, 0200000, 0, &err);
    long long now = (long long)clock_time();
    while (f && old < 32 && vfs_readdir(f, &de) > 0) {
        const char *z = strrchr(de.name, '.');
        long long when = z ? (long long)kstrtol(z + 1, 0, 10) : 0;
        if (when > 0 && now - when > (long long)GONE_DAYS * 86400 && strlen(de.name) < sizeof names[0]) strlcpy(names[old++], de.name, sizeof names[0]);
    }
    if (f) vfs_close(f);
    for (int i = 0; i < old; i++) { ksnprintf(to, sizeof to, "%s/.trash/%s", acct, names[i]); dv_unlink(to); }
    if (moved) klog(KLOG_INFO, TAG ": %d talk files the window put aside or deleted left the account's copy (kept %d days)", moved, GONE_DAYS);
}

static uint64_t out_at;
static int64_t out_since;                                    /* the time (s) of the last talks_out: older files are as they were */
void talks_in(void)
{
    char was[200] = "", *d = 0;
    size_t n = 0;
    if (!acct_dir()) return;
    vfs_mkdir_p(KP_TALKS, 0700);
    if (!vfs_read_all(KP_TALKS "/.account", (void **)&d, &n, 512) && d) { strlcpy(was, d, KMIN(n + 1, sizeof was)); char *z = strchr(was, '\n'); if (z) *z = 0; }
    kmfree(d);
    int other = was[0] && strcmp(was, home), back = 0, in, out;
    if (other && was[0] == '/') {                            /* another account's talks: into its own copy, then away from here */
        char theirs[260];
        ksnprintf(theirs, sizeof theirs, "%s/.local/share/devios/devibuilder", was);
        gone(theirs);                                        /* what its window put aside or deleted, first */
        back = sync(KP_TALKS, theirs, 0, 0);
        clear_work();
    }
    gone(mine);                                              /* what the window put aside or deleted does not come back */
    in = sync(mine, KP_TALKS, 0, 1);                            /* a new install with the homes taken along: they come back here */
    if (!was[0]) in += from_another_drive();                 /* only on the very first start of this install: never another account's talks */
    out = sync(KP_TALKS, mine, 0, 0);                           /* the first time: what is here becomes the account's */
    char s[200];
    int l = ksnprintf(s, sizeof s, "%s\n", home);
    if (strcmp(was, home)) write_file(KP_TALKS "/.account", s, (size_t)l);
    out_at = clock_ms();
    out_since = clock_time() - 2;
    klog(KLOG_INFO, TAG ": the account's talks: %d files in, %d out%s", in, out, other ? ", another account's put back first" : back ? "" : "");
}

void talks_out(int now)
{
    if (!mine[0] || (!now && clock_ms() - out_at < T_EVERY)) return;
    out_at = clock_ms();
    int64_t t = clock_time() - 2;
    gone(mine);
    int n = sync(KP_TALKS, mine, out_since, 0);
    out_since = t;
    if (n) klog(KLOG_INFO, TAG ": the account's talks: %d files kept", n);
}
