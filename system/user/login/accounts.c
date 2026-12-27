/* accounts.c -- the accounts file and the account that signed in (accounts.h, docs/accounts.md). */
#include "accounts.h"
#include "klib.h"
#include "vfs.h"
#include "dvsys.h"

#define NR_FSYNC 74
#define NR_CHOWN 92

static const char *const pw_words[] = { "none", "first", "set", "renew" };
const char *acct_pw_word(int pw) { return pw >= 0 && pw <= AP_RENEW ? pw_words[pw] : "none"; }

int acct_scale_fix(int s)
{
    if (s < 100) s = 100;
    if (s > 200) s = 200;
    return (s + 12) / 25 * 25;
}

int acct_name_ok(const char *s)
{
    int n = 0;
    if (!s || !(*s >= 'a' && *s <= 'z')) return 0;
    for (; *s; s++, n++) {
        char c = *s;
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_')) return 0;
    }
    return n < ACCT_NAME;
}

static void implicit(struct acct *a)
{
    memset(a, 0, sizeof *a);
    strlcpy(a->name, "user", sizeof a->name);       /* USER=user, as before accounts */
    a->uid = 1000;
    a->admin = 1;
    a->scale = 100;
    a->pw = AP_NONE;
    strlcpy(a->home, ACCT_OLD_HOME, sizeof a->home);
}

/* one line; 0 or -1 (skipped) */
static void word_end(char *p) { for (; *p; p++) if (*p == ' ' || *p == '\r' || *p == '\t' || *p == ':') { *p = 0; break; } }
static int pic_ok(const char *s)                    /* "photo" or a short id of small letters */
{
    if (!*s || strlen(s) >= ACCT_PIC) return 0;
    for (; *s; s++) if (*s < 'a' || *s > 'z') return 0;
    return 1;
}
static int line_parse(char *l, struct acct *a)
{
    char *f[7];
    int n = 0;
    while (*l == ' ' || *l == '\t') l++;
    if (!*l || *l == '#') return -1;
    f[n++] = l;
    for (char *p = l; *p && n < 7; p++) if (*p == ':') { *p = 0; f[n++] = p + 1; }
    if (n < 6) return -1;
    word_end(f[5]);
    if (n > 6) word_end(f[6]);
    memset(a, 0, sizeof *a);
    if (!acct_name_ok(f[0])) return -1;
    strlcpy(a->name, f[0], sizeof a->name);
    a->uid = (int)kstrtol(f[1], 0, 10);
    if (a->uid < 1 || a->uid > 65000) return -1;
    a->admin = !strcmp(f[2], "yes") || !strcmp(f[2], "1");
    if (f[3][0] != '/') ksnprintf(a->home, sizeof a->home, "/home/%s", a->name);
    else strlcpy(a->home, f[3], sizeof a->home);
    a->scale = acct_scale_fix((int)kstrtol(f[4], 0, 10));
    a->pw = AP_NONE;
    for (int i = 0; i <= AP_RENEW; i++) if (!strcmp(f[5], pw_words[i])) a->pw = i;
    if (n > 6 && pic_ok(f[6])) strlcpy(a->pic, f[6], sizeof a->pic);
    return 0;
}

int acct_photo_path(const struct acct *a, char *out, size_t cap)
{
    static const char *const ext[] = { "png", "jpg", "jpeg" };
    struct vfs_stat st;
    for (int i = 0; i < 3; i++) {
        ksnprintf(out, cap, "%s/%s.%s", ACCT_PICDIR, a->name, ext[i]);
        if (!vfs_stat(out, &st) && S_ISREG(st.mode) && st.size > 0) return 0;
    }
    out[0] = 0;
    return -ENOENT;
}

const char *acct_picture(const struct acct *a, const char *dflt, char *buf, size_t cap)
{
    if (!strcmp(a->pic, "photo")) return acct_photo_path(a, buf, cap) ? dflt : buf;   /* gone: the drawn one */
    return a->pic[0] ? a->pic : dflt;
}

int acct_has_file(void)
{
    struct vfs_stat st;
    return !vfs_stat(ACCT_FILE, &st);
}

int acct_load(struct acct *a, int max)
{
    void *d = 0;
    size_t len = 0;
    int n = 0;
    if (max < 1) return 0;
    if (!vfs_read_all(ACCT_FILE, &d, &len, 16384) && d) {
        for (char *l = d, *e; l && *l && n < max; l = e) {
            e = strchr(l, '\n');
            if (e) *e++ = 0;
            struct acct t;
            if (line_parse(l, &t)) continue;
            if (acct_find(a, n, t.name) >= 0 || acct_find_uid(a, n, t.uid) >= 0) continue;     /* the first one counts */
            a[n++] = t;
        }
        kmfree(d);
    }
    if (!n) { implicit(&a[0]); n = 1; }
    return n;
}

int acct_find(const struct acct *a, int n, const char *name)
{
    for (int i = 0; i < n; i++) if (!strcmp(a[i].name, name)) return i;
    return -1;
}

int acct_find_uid(const struct acct *a, int n, int uid)
{
    for (int i = 0; i < n; i++) if (a[i].uid == uid) return i;
    return -1;
}

int acct_next_uid(const struct acct *a, int n)
{
    int u = 1000;
    for (int i = 0; i < n; i++) if (a[i].uid >= u) u = a[i].uid + 1;
    return u;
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
    return rc;
}

int acct_photo_put(const struct acct *a, const void *png, size_t n)
{
    char path[128];
    vfs_mkdir_p(ACCT_PICDIR, 0755);
    ksnprintf(path, sizeof path, "%s/%s.png", ACCT_PICDIR, a->name);
    int rc = put_file(path, png, n, 0644);
    if (rc) return rc;
    ksnprintf(path, sizeof path, "%s/%s.jpg", ACCT_PICDIR, a->name);
    dv_unlink(path);
    ksnprintf(path, sizeof path, "%s/%s.jpeg", ACCT_PICDIR, a->name);
    dv_unlink(path);
    return 0;
}

int acct_photo_drop(const struct acct *a)
{
    char path[128];
    int gone = 0;
    while (!acct_photo_path(a, path, sizeof path) && gone < 3) { dv_unlink(path); gone++; }
    return gone;
}

int acct_save(const struct acct *a, int n)
{
    char *b = kmalloc(16384);
    if (!b) return -ENOMEM;
    int k = ksnprintf(b, 16384, "# DeviOS accounts (Settings > Accounts): name:uid:admin:home:scale:password[:picture]\n"
                                "# password: none, first (set on first sign-in), set, renew (a new one at the next sign-in)\n"
                                "# picture: horizon, peaks, waves, orbit, leaf, letter, or photo (" ACCT_PICDIR "/NAME.png)\n");
    for (int i = 0; i < n && k < 16000; i++) {
        k += ksnprintf(b + k, 16384 - (size_t)k, "%s:%d:%s:%s:%d:%s", a[i].name, a[i].uid, a[i].admin ? "yes" : "no",
                       a[i].home, acct_scale_fix(a[i].scale), acct_pw_word(a[i].pw));
        if (a[i].pic[0] && pic_ok(a[i].pic)) k += ksnprintf(b + k, 16384 - (size_t)k, ":%s", a[i].pic);
        k += ksnprintf(b + k, 16384 - (size_t)k, "\n");
    }
    vfs_mkdir_p("/etc/devios", 0755);
    int rc = put_file(ACCT_FILE, b, (size_t)k, 0644);
    kmfree(b);
    return rc;
}

int acct_scale_put(int pct)
{
    char b[16];
    vfs_mkdir_p(ACCT_RUNDIR, 0755);
    int n = ksnprintf(b, sizeof b, "%d\n", acct_scale_fix(pct));
    return put_file(ACCT_SCALE, b, (size_t)n, 0644);
}

int acct_signed_in(const struct acct *a)
{
    char b[200];
    vfs_mkdir_p(ACCT_RUNDIR, 0755);
    int n = ksnprintf(b, sizeof b, "%d %s %s %d %d\n", a->uid, a->name, a->home, acct_scale_fix(a->scale), a->admin);
    int rc = put_file(ACCT_RUN, b, (size_t)n, 0644);
    int r2 = acct_scale_put(a->scale);
    return rc ? rc : r2;
}

/* the display size of the account on the screen, for good (Home's Text size, Settings > Appearance): its line in the
 * accounts file, /run/devios/account and /run/devios/scale.  -ENOENT: no accounts file (the caller keeps the machine's) */
int acct_scale_set_current(int pct)
{
    struct acct me, all[ACCT_MAX];
    if (!acct_has_file() || acct_current(&me)) return -ENOENT;
    int n = acct_load(all, ACCT_MAX), i = acct_find_uid(all, n, me.uid);
    if (i < 0) return -ENOENT;
    all[i].scale = acct_scale_fix(pct);
    int rc = acct_save(all, n);
    me.scale = all[i].scale;
    int r2 = acct_signed_in(&me);
    return rc ? rc : r2;
}

int acct_signed_out(void)
{
    int r = dv_unlink(ACCT_RUN);
    return r == -ENOENT ? 0 : r;
}

int acct_current(struct acct *out)
{
    void *d = 0;
    size_t len = 0;
    if (vfs_read_all(ACCT_RUN, &d, &len, 512) || !d) return -ENOENT;
    char *s = d, *e;
    memset(out, 0, sizeof *out);
    out->uid = (int)kstrtol(s, &e, 10);
    int k = 0;
    s = e;
    while (*s == ' ') s++;
    while (*s && *s != ' ' && k < ACCT_NAME - 1) out->name[k++] = *s++;
    while (*s == ' ') s++;
    k = 0;
    while (*s && *s != ' ' && k < ACCT_HOME - 1) out->home[k++] = *s++;
    out->scale = acct_scale_fix((int)kstrtol(s, &e, 10));
    out->admin = (int)kstrtol(e, 0, 10) != 0;
    kmfree(d);
    if (out->uid < 1 || !out->name[0] || out->home[0] != '/') return -ENOENT;
    /* the file's line has the password state and may say more: it wins where it has the account */
    struct acct all[ACCT_MAX];
    int n = acct_load(all, ACCT_MAX), i = acct_find_uid(all, n, out->uid);
    if (i >= 0 && !strcmp(all[i].name, out->name)) { int sc = out->scale; *out = all[i]; out->scale = all[i].scale ? all[i].scale : sc; }
    return 0;
}

static void own(const char *path, int uid)
{
    /* linux.ko answers chown with 0 and changes nothing yet (every program is uid 0): the call is here for when
     * it does (docs/accounts.md, "uid") */
    dv_syscall(NR_CHOWN, (long)path, uid, uid, 0, 0, 0);
}

int acct_home_make(const struct acct *a)
{
    static const char *const sub[] = { "", "/.config", "/.config/devios", "/Documents", "/Downloads", "/Pictures", 0 };
    char p[ACCT_HOME + 32];
    vfs_mkdir_p("/home", 0755);
    for (int i = 0; sub[i]; i++) {
        ksnprintf(p, sizeof p, "%s%s", a->home, sub[i]);
        struct vfs_stat st;
        int had = !vfs_stat(p, &st);
        if (!had) {
            int r = vfs_mkdir_p(p, i ? 0755 : 0700);
            if (r) return r;
            own(p, a->uid);
        }
    }
    return 0;
}

void acct_conf_path(const struct acct *a, const char *name, char *out, size_t cap)
{
    ksnprintf(out, cap, "%s/.config/devios/%s", a->home, name);
}

/* an accounts file and nobody signed in yet (the start signs one in soon): what starts for an account waits */
int acct_signin_pending(void)
{
    struct vfs_stat st;
    return acct_has_file() && vfs_lstat(ACCT_RUN, &st) != 0;
}

/* one line of /etc/passwd or /etc/group: field f (0..), or 0 */
static int field_of(const char *l, size_t n, int f, char *out, size_t cap)
{
    size_t i = 0, k = 0;
    for (int at = 0; at < f; i++) {
        if (i >= n) return 0;
        if (l[i] == ':') at++;
    }
    while (i < n && l[i] != ':' && k + 1 < cap) out[k++] = l[i++];
    out[k] = 0;
    return 1;
}

static int is_acct(const struct acct *a, int na, const char *name, int id)
{
    for (int i = 0; i < na; i++) if (!strcmp(a[i].name, name) || a[i].uid == id) return 1;
    return 0;
}

/* lines of FILE kept (not an account's own, by name or id), then the accounts' lines; written when it differs */
static int etc_put(const char *path, const struct acct *a, int na, int group)
{
    void *d = 0;
    size_t n = 0;
    char *b = kmalloc(16384), name[48], idw[16], members[256];
    if (!b) return -ENOMEM;
    int k = 0;
    if (!vfs_read_all(path, &d, &n, 12288) && d) {
        for (char *l = d, *end = (char *)d + n; l < end; ) {
            char *e = memchr(l, '\n', (size_t)(end - l));
            size_t len = e ? (size_t)(e - l) : (size_t)(end - l);
            field_of(l, len, 0, name, sizeof name);
            field_of(l, len, 2, idw, sizeof idw);
            int id = idw[0] ? (int)kstrtol(idw, 0, 10) : -1;
            int mine = len && l[0] != '#' && is_acct(a, na, name, id);
            if (!mine && !(len && !strcmp(name, "user") && id == 1000)) {      /* the old account 1 goes too */
                if (group && (!strcmp(name, "wheel") || !strcmp(name, "users"))) {
                    /* wheel: the administrators; users: every account */
                    int m = 0;
                    members[0] = 0;
                    for (int i = 0; i < na; i++)
                        if (!strcmp(name, "users") || a[i].admin)
                            m += ksnprintf(members + m, sizeof members - (size_t)m, "%s%s", m ? "," : "", a[i].name);
                    k += ksnprintf(b + k, 16384 - (size_t)k, "%s:x:%s:%s\n", name, idw, members);
                } else if (len && k + (int)len + 2 < 16000) {
                    memcpy(b + k, l, len);
                    k += (int)len;
                    b[k++] = '\n';
                }
            }
            l = e ? e + 1 : end;
        }
    }
    for (int i = 0; i < na && k < 16000; i++)
        k += group ? ksnprintf(b + k, 16384 - (size_t)k, "%s:x:%d:\n", a[i].name, a[i].uid)
                   : ksnprintf(b + k, 16384 - (size_t)k, "%s:x:%d:%d:%s:%s:/bin/bash\n", a[i].name, a[i].uid, a[i].uid,
                               a[i].name, a[i].home);
    int rc = 0;
    if (!d || n != (size_t)k || memcmp(d, b, (size_t)k)) rc = put_file(path, b, (size_t)k, 0644);
    kmfree(b);
    if (d) kmfree(d);
    return rc;
}

int acct_etc_sync(void)
{
    struct acct a[ACCT_MAX];
    if (!acct_has_file()) return 0;               /* the public DeviOS: data/etc's "user" as it is */
    int na = acct_load(a, ACCT_MAX);
    if (na <= 0) return 0;
    int r1 = etc_put("/etc/passwd", a, na, 0), r2 = etc_put("/etc/group", a, na, 1);
    return r1 ? r1 : r2;
}
