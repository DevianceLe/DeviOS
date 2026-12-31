/* own_conf.c -- the settings files that DeviBuilder's changes of DeviOS may have written (own.h, undo-all).
 *
 * WHY.  A changed program writes its own settings (a changed dv-settings wrote sensors.conf, a changed dv-power power.conf), and a command or an
 *   action can write them too.  None of that is a part of a set, so taking the sets back left those files as DeviBuilder's code had made them.
 * HOW.  The first time something of DeviBuilder's may write them (a set goes in: own_put; an action or a command runs: act_run.c) every file below
 *   own_conf_etc is copied as it is into own_conf_dir: the baseline.  Later times change nothing: what came since is seen by comparing.
 *   "Undo all DeviBuilder changes to DeviOS" (dv-recovery own-back) puts back each file that differs from it, removes each that came since, and keeps
 *   what it replaced in its copy (conf-now/), so that the undo can be taken back (own_conf_redo).  The baseline then goes into that copy too; the next
 *   change of DeviBuilder's makes a new one.
 * ONLY DEVIBUILDER'S. The LLM
 *   panel was down for hours.  So around each action and command of DeviBuilder's (act_run.c) own_conf_mark() looks at the files before and after: what
 *   changed in between is DeviBuilder's ("w SHA PATH" in OWN_CONF/wrote), what changed before it since the last look is someone else's (the baseline takes
 *   it, "o - PATH").  The undo takes back only files whose content now is what DeviBuilder wrote; the others are named and left as they are.  Settings
 *   that a changed program of a set writes by itself while it runs are not seen being written: they count as someone else's.
 * NEVER.  Keys and certificates (*.pem, *.key, *.crt), links, files over OWN_CONF_FILE, hidden and temporary names.  A file that is now exactly what
 *   DeviOS's signed list says (an update wrote it) is DeviOS's, not DeviBuilder's: left alone where own_listed_sha is linked (dv-recovery).
 * Works on the PC too. */
#include "own.h"
#include "dvsys.h"
#include "klib.h"
#include "debug.h"
#include "vfs.h"
#include "clock.h"
#include "tls.h"

const char *own_conf_etc = "/etc/devios";
const char *own_conf_dir = OWN_CONF;

#define LIST_MAX (96u * 1024)

static int ends(const char *s, const char *e) { size_t a = strlen(s), b = strlen(e); return a >= b && !strcmp(s + a - b, e); }
static int skip(const char *name)
{
    return name[0] == '.' || ends(name, ".pem") || ends(name, ".key") || ends(name, ".crt") || ends(name, ".new") || ends(name, ".tmp") || ends(name, "~")
        || strchr(name, ' ') || strlen(name) > 100;
}

static void hex(const uint8_t h[32], char o[65]) { for (int i = 0; i < 32; i++) ksnprintf(o + 2 * i, 3, "%02x", h[i]); }
static void sha_mem(const void *p, size_t n, char o[65])
{
    struct sha256_ctx s;
    uint8_t h[32];
    sha256_init(&s);
    sha256_update(&s, p, n);
    sha256_final(&s, h);
    hex(h, o);
}
/* the file's SHA in hex; "" it is not there (or is no plain file).  -errno: it cannot be read */
static int sha_file(const char *path, char o[65])
{
    struct vfs_stat st;
    void *d = 0;
    size_t n = 0;
    o[0] = 0;
    if (vfs_lstat(path, &st) || !S_ISREG(st.mode)) return 0;
    int rc = vfs_read_all(path, &d, &n, OWN_CONF_FILE);
    if (!rc) sha_mem(d ? d : "", n, o);
    kmfree(d);
    return rc;
}

/* bytes to path the safe way: path.undo, fsync, rename.  mode: the one the file had, else 0644 */
static int put_bytes(const char *path, const void *p, size_t n, uint32_t mode)
{
    char t[300];
    ksnprintf(t, sizeof t, "%s.undo", path);
    int fd = dv_open(t, DV_O_WRONLY | DV_O_CREAT | DV_O_TRUNC | DV_O_CLOEXEC | O_NOFOLLOW, mode ? mode : 0644);
    if (fd < 0) return fd;
    long rc = 0;
    for (size_t at = 0; at < n && !rc; ) {
        long w = dv_write(fd, (const char *)p + at, n - at);
        if (w == -EINTR) continue;
        if (w <= 0) rc = w ? w : -ENOSPC;
        else at += (size_t)w;
    }
    long e = dv_syscall(74 /* fsync */, fd, 0, 0, 0, 0, 0);
    dv_close(fd);
    if (!rc) rc = e;
    if (!rc && mode) rc = dv_syscall(90 /* chmod */, (long)t, mode & 07777, 0, 0, 0, 0);
    if (!rc) rc = dv_rename(t, path);
    if (rc) dv_unlink(t);
    return (int)rc;
}
static int copy_file(const char *from, const char *to, uint32_t mode)
{
    void *d = 0;
    size_t n = 0;
    int rc = vfs_read_all(from, &d, &n, OWN_CONF_FILE);
    if (!rc) rc = put_bytes(to, d ? d : "", n, mode);
    kmfree(d);
    return rc;
}

/* ------------------------------------------------------------ folders */
static int list_dir(const char *dir, char (*l)[104], int most)
{
    int e = 0, n = 0;
    vfs_file *d = vfs_open(dir, O_RDONLY | O_DIRECTORY, 0, &e);
    struct vfs_dirent de;
    while (d && n < most && vfs_readdir(d, &de) == 1) if (strcmp(de.name, ".") && strcmp(de.name, "..") && strlen(de.name) < 104) strlcpy(l[n++], de.name, 104);
    if (d) vfs_close(d);
    return n;
}
void own_rm_tree(const char *path)
{
    struct vfs_stat st;
    if (vfs_lstat(path, &st)) return;
    if (S_ISDIR(st.mode)) {
        char (*l)[104] = kmalloc(512 * sizeof *l), p[400];
        int n = l ? list_dir(path, l, 512) : 0;
        for (int i = 0; i < n; i++) { ksnprintf(p, sizeof p, "%s/%s", path, l[i]); own_rm_tree(p); }
        kmfree(l);
        vfs_rmdir(path);
    } else dv_unlink(path);
}
int own_copy_tree(const char *from, const char *to)
{
    struct vfs_stat st;
    if (vfs_lstat(from, &st)) return 0;
    if (!S_ISDIR(st.mode)) {
        if (!S_ISREG(st.mode)) return 0;
        /* sets can be large (a kernel.bin): by pieces, not whole */
        static char b[64 * 1024];
        char t[420];
        ksnprintf(t, sizeof t, "%s.cp", to);
        int in = dv_open(from, DV_O_CLOEXEC, 0), out = in < 0 ? in : dv_open(t, DV_O_WRONLY | DV_O_CREAT | DV_O_TRUNC | DV_O_CLOEXEC, 0600);
        long rc = in < 0 ? in : out < 0 ? out : 0, k;
        while (!rc && (k = dv_read(in, b, sizeof b)) != 0) {
            if (k == -EINTR) continue;
            if (k < 0) { rc = k; break; }
            for (long at = 0; !rc && at < k; ) { long w = dv_write(out, b + at, (size_t)(k - at)); if (w == -EINTR) continue; if (w <= 0) rc = w ? w : -ENOSPC; else at += w; }
        }
        if (out >= 0) { long e = dv_syscall(74, out, 0, 0, 0, 0, 0); dv_close(out); if (!rc) rc = e; }
        if (in >= 0) dv_close(in);
        if (!rc) rc = dv_rename(t, to);
        if (rc) dv_unlink(t);
        return (int)rc;
    }
    char (*l)[104] = kmalloc(512 * sizeof *l), a[420], b2[420];
    if (!l) return -ENOMEM;
    int n = list_dir(from, l, 512), rc = vfs_mkdir_p(to, 0700);
    if (rc == -EEXIST) rc = 0;
    for (int i = 0; i < n && !rc; i++) {
        ksnprintf(a, sizeof a, "%s/%s", from, l[i]);
        ksnprintf(b2, sizeof b2, "%s/%s", to, l[i]);
        rc = own_copy_tree(a, b2);
    }
    kmfree(l);
    return rc;
}

/* every settings file below own_conf_etc, two folders deep: "sensors.conf", "audio/mixer.conf" */
static int walk(const char *rel, char (*out)[160], int n, int depth)
{
    char dir[300], p[400], r[160];
    struct vfs_stat st;
    char (*l)[104] = kmalloc(256 * sizeof *l);
    if (!l) return n;
    ksnprintf(dir, sizeof dir, "%s%s%s", own_conf_etc, rel[0] ? "/" : "", rel);
    int k = list_dir(dir, l, 256);
    for (int i = 0; i < k && n < OWN_CONF_MAX; i++) {
        if (skip(l[i])) continue;
        ksnprintf(r, sizeof r, "%s%s%s", rel, rel[0] ? "/" : "", l[i]);
        ksnprintf(p, sizeof p, "%s/%s", own_conf_etc, r);
        if (vfs_lstat(p, &st)) continue;
        if (S_ISDIR(st.mode)) { if (depth < 2) n = walk(r, out, n, depth + 1); continue; }
        if (!S_ISREG(st.mode) || st.size > OWN_CONF_FILE) continue;
        strlcpy(out[n++], r, 160);
    }
    kmfree(l);
    return n;
}

/* ------------------------------------------------------------ the list: "devios-conf 1", "since T", "f N SHA|- PATH" */
static int rel_ok(const char *r)
{
    if (!r[0] || r[0] == '/' || strstr(r, "..") || strlen(r) >= 160) return 0;
    for (const char *s = r; *s; s++) if ((uint8_t)*s <= ' ' || *s == '\\') return 0;
    return 1;
}
/* the list in dir; 0 (no list: n 0), -EPROTO */
static int list_read(const char *dir, struct own_conf *c)
{
    char p[300];
    void *d = 0;
    size_t n = 0;
    memset(c, 0, sizeof *c);
    ksnprintf(p, sizeof p, "%s/list", dir);
    int rc = vfs_read_all(p, &d, &n, LIST_MAX);
    if (rc == -ENOENT) return 0;
    if (rc) return rc;
    char *s = d;
    c->have = 1;
    if (strncmp(s, "devios-conf 1\n", 14)) { kmfree(d); return -EPROTO; }
    for (char *l = s; l && *l; ) {
        char *e = strchr(l, '\n');
        if (e) *e = 0;
        if (!strncmp(l, "since ", 6)) c->since = (uint64_t)kstrtoull(l + 6, 0, 10);
        else if (!strncmp(l, "f ", 2) && c->nfile < OWN_CONF_MAX) {
            struct own_conf_file *f = &c->file[c->nfile];
            char *t;
            memset(f, 0, sizeof *f);
            f->n = (int)kstrtol(l + 2, &t, 10);
            while (*t == ' ') t++;
            char *sp = strchr(t, ' ');
            if (f->n > 0 && sp && (sp - t == 64 || (sp - t == 1 && *t == '-'))) {
                if (*t != '-') { memcpy(f->before, t, 64); f->before[64] = 0; }
                if (rel_ok(sp + 1)) { strlcpy(f->path, sp + 1, sizeof f->path); c->nfile++; }
            }
        }
        l = e ? e + 1 : 0;
    }
    kmfree(d);
    return 0;
}
static int list_write(const char *dir, const struct own_conf *c, int now)
{
    char p[300];
    size_t cap = 64 + (size_t)c->nfile * 240, o = 0;
    char *b = kmalloc(cap);
    if (!b) return -ENOMEM;
    o += (size_t)ksnprintf(b + o, cap - o, "devios-conf 1\nsince %llu\n", (unsigned long long)c->since);
    for (int i = 0; i < c->nfile; i++) {
        const char *h = now ? c->file[i].now : c->file[i].before;
        o += (size_t)ksnprintf(b + o, cap - o, "f %d %s %s\n", c->file[i].n, h[0] ? h : "-", c->file[i].path);
    }
    ksnprintf(p, sizeof p, "%s/list", dir);
    int rc = put_bytes(p, b, o, 0600);
    kmfree(b);
    return rc;
}

/* ------------------------------------------------------------ the calls */
int own_conf_snap(void)
{
    struct own_conf *c = kzalloc(sizeof *c);
    char (*r)[160] = kmalloc(OWN_CONF_MAX * sizeof *r), p[400], q[400];
    int rc = c && r ? list_read(own_conf_dir, c) : -ENOMEM, k = 0;
    if (rc || c->have) { kmfree(c); kmfree(r); return rc == -EPROTO ? 0 : rc; }      /* there is one (a damaged one is not made anew: the undo says so) */
    if ((rc = vfs_mkdir_p(own_conf_dir, 0700)) == -EEXIST) rc = 0;
    int n = rc ? 0 : walk("", r, 0, 0);
    for (int i = 0; i < n; i++) {
        struct own_conf_file *f = &c->file[c->nfile];
        void *d = 0;
        size_t len = 0;
        ksnprintf(p, sizeof p, "%s/%s", own_conf_etc, r[i]);
        if (vfs_read_all(p, &d, &len, OWN_CONF_FILE)) continue;
        f->n = ++k;
        ksnprintf(q, sizeof q, "%s/%d", own_conf_dir, f->n);
        if (put_bytes(q, d ? d : "", len, 0600)) { kmfree(d); continue; }
        sha_mem(d ? d : "", len, f->before);
        strlcpy(f->path, r[i], sizeof f->path);
        c->nfile++;
        kmfree(d);
    }
    c->since = (uint64_t)clock_time();
    if (!rc) rc = list_write(own_conf_dir, c, 0);            /* the list last: without it the baseline is not there */
    if (!rc) klog(KLOG_NOTICE, "own: settings as they are before DeviBuilder's change: %d files kept", c->nfile);
    kmfree(c);
    kmfree(r);
    return rc;
}

/* ------------------------------------------------------------ OWN_CONF/wrote: what DeviBuilder itself wrote */
#define WROTE_MAX (64u * 1024)
static char *wrote_read(void)
{
    char p[300];
    void *d = 0;
    size_t n = 0;
    ksnprintf(p, sizeof p, "%s/wrote", own_conf_dir);
    if (vfs_read_all(p, &d, &n, 4 * WROTE_MAX) || !d) { kmfree(d); return 0; }
    return d;
}
/* the last line of rel: 1 DeviBuilder wrote it (sha "" it deleted it), 2 someone else changed it since, 0 neither */
static int wrote_of(const char *w, const char *rel, char sha[65])
{
    int r = 0;
    size_t rl = strlen(rel);
    sha[0] = 0;
    for (const char *l = w; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : 0) {
        if ((l[0] != 'w' && l[0] != 'o') || l[1] != ' ') continue;
        const char *h = l + 2, *sp = strchr(h, ' ');
        if (!sp || (sp - h != 64 && sp - h != 1) || strncmp(sp + 1, rel, rl) || (sp[1 + rl] != '\n' && sp[1 + rl])) continue;
        r = l[0] == 'w' ? 1 : 2;
        if (r == 1 && sp - h == 64) { memcpy(sha, h, 64); sha[64] = 0; } else sha[0] = 0;
    }
    return r;
}
static int wrote_add(char how, const char *sha, const char *rel)
{
    char p[300], l[260];
    struct vfs_stat st;
    ksnprintf(p, sizeof p, "%s/wrote", own_conf_dir);
    if (!vfs_stat(p, &st) && st.size > WROTE_MAX) {          /* long: the last line of each path only */
        char *w = wrote_read(), (*r)[160] = kmalloc(OWN_CONF_MAX * sizeof *r), h[65];
        size_t cap = (size_t)OWN_CONF_MAX * 240, o = 0;
        char *b = kmalloc(cap);
        int n = 0;
        for (const char *x = w; x && *x && r && b; x = strchr(x, '\n') ? strchr(x, '\n') + 1 : 0) {
            const char *sp = strchr(x + 2, ' '), *e = strchr(x, '\n');
            if (!sp || (e && sp > e) || ((x[0] != 'w' && x[0] != 'o'))) continue;
            char rr[160];
            int len = (int)((e ? e : x + strlen(x)) - sp - 1), seen = 0;
            if (len <= 0 || len >= 160) continue;
            memcpy(rr, sp + 1, (size_t)len);
            rr[len] = 0;
            for (int i = 0; i < n && !seen; i++) seen = !strcmp(r[i], rr);
            if (seen || n >= OWN_CONF_MAX) continue;
            strlcpy(r[n++], rr, 160);
            int k = wrote_of(w, rr, h);
            o += (size_t)ksnprintf(b + o, cap - o, "%c %s %s\n", k == 1 ? 'w' : 'o', k == 1 && h[0] ? h : "-", rr);
        }
        if (b && r) put_bytes(p, b, o, 0600);
        kmfree(w);
        kmfree(r);
        kmfree(b);
    }
    int fd = dv_open(p, DV_O_WRONLY | DV_O_CREAT | DV_O_APPEND | DV_O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return fd;
    int n = ksnprintf(l, sizeof l, "%c %s %s\n", how, sha && sha[0] ? sha : "-", rel);
    long w = dv_write(fd, l, (size_t)n);
    dv_syscall(74, fd, 0, 0, 0, 0, 0);
    dv_close(fd);
    return w == n ? 0 : w < 0 ? (int)w : -EIO;
}

/* the files as they were right before DeviBuilder's action: rel and SHA ("" not there) */
static struct { char path[160], sha[65]; } pre[OWN_CONF_MAX];
static int npre = -1;
static int pre_add(const char *rel, const char *sha)
{
    for (int i = 0; i < npre; i++) if (!strcmp(pre[i].path, rel)) return i;
    if (npre >= OWN_CONF_MAX) return -1;
    strlcpy(pre[npre].path, rel, sizeof pre[0].path);
    strlcpy(pre[npre].sha, sha, sizeof pre[0].sha);
    return npre++;
}

int own_conf_mark(int end)
{
    struct own_conf *c = kzalloc(sizeof *c);
    char (*r)[160] = kmalloc(OWN_CONF_MAX * sizeof *r), p[400], q[400], h[65], w[65];
    int rc = c && r ? list_read(own_conf_dir, c) : -ENOMEM, n = 0, changed = 0;
    if (rc || !c->have) goto out;                            /* no baseline: own_conf_snap() comes first */
    n = walk("", r, 0, 0);
    if (end) {                                               /* what changed while DeviBuilder's action ran is DeviBuilder's */
        if (npre < 0) goto out;
        for (int i = 0; i < n; i++) {
            ksnprintf(p, sizeof p, "%s/%s", own_conf_etc, r[i]);
            if (sha_file(p, h)) continue;
            int k = -1;
            for (int j = 0; j < npre && k < 0; j++) if (!strcmp(pre[j].path, r[i])) k = j;
            if (k < 0 ? h[0] != 0 : strcmp(pre[k].sha, h)) { wrote_add('w', h, r[i]); changed++; }
        }
        for (int j = 0; j < npre; j++) {                     /* and what it deleted */
            int there = 0;
            for (int i = 0; i < n && !there; i++) there = !strcmp(r[i], pre[j].path);
            if (!there && pre[j].sha[0]) { wrote_add('w', "", pre[j].path); changed++; }
        }
        if (changed) klog(KLOG_NOTICE, "own: DeviBuilder's action changed %d settings files", changed);
        npre = -1;
        goto out;
    }
    /* before: each file as it is now; one that is not as DeviBuilder or the baseline left it was changed by someone else since: the baseline takes it */
    char *wl = wrote_read();
    int top = 0;
    npre = 0;
    for (int i = 0; i < c->nfile; i++) top = KMAX(top, c->file[i].n);
    for (int i = 0; i < n; i++) {
        ksnprintf(p, sizeof p, "%s/%s", own_conf_etc, r[i]);
        if (sha_file(p, h)) continue;
        pre_add(r[i], h);
    }
    for (int i = 0; i < c->nfile; i++) pre_add(c->file[i].path, "");     /* a file of the baseline that is gone now */
    for (int i = 0; i < npre; i++) {
        struct own_conf_file *f = 0;
        for (int k = 0; k < c->nfile && !f; k++) if (!strcmp(c->file[k].path, pre[i].path)) f = &c->file[k];
        int k = wrote_of(wl ? wl : "", pre[i].path, w);
        const char *last = k == 1 ? w : f ? f->before : "";
        if (!strcmp(last, pre[i].sha)) continue;             /* as DeviBuilder or the baseline left it */
        if (!f) {
            if (c->nfile >= OWN_CONF_MAX) continue;
            f = &c->file[c->nfile++];
            memset(f, 0, sizeof *f);
            strlcpy(f->path, pre[i].path, sizeof f->path);
            f->n = ++top;
        }
        f->before[0] = 0;
        if (pre[i].sha[0]) {
            ksnprintf(p, sizeof p, "%s/%s", own_conf_etc, pre[i].path);
            ksnprintf(q, sizeof q, "%s/%d", own_conf_dir, f->n);
            if (copy_file(p, q, 0600)) continue;             /* the baseline keeps what it had: nothing is lost, the undo names it */
            if (sha_file(q, h) || strcmp(h, pre[i].sha)) continue;
            strlcpy(f->before, pre[i].sha, sizeof f->before);
        }
        wrote_add('o', "", pre[i].path);
        changed++;
    }
    kmfree(wl);
    if (changed) {
        rc = list_write(own_conf_dir, c, 0);
        klog(KLOG_NOTICE, "own: %d settings files were changed by someone else since DeviBuilder's last action: they are the baseline now", changed);
    }
out:
    kmfree(c);
    kmfree(r);
    return rc;
}

static int in_signed(const char *rel, const char *sha)       /* 1: DeviOS's signed list has exactly this file there */
{
    char p[300], s[65];
    if (!own_listed_sha || !sha[0]) return 0;
    ksnprintf(p, sizeof p, "%s/%s", own_conf_etc, rel);
    return own_listed_sha(p, s) == 1 && !strcmp(s, sha);
}
/* f: its before and now are set.  DeviBuilder's (how as it differs), or OWN_CONF_OTHER; 0: leave it out (the same, or DeviOS's own) */
static int judge(struct own_conf_file *f, const char *wl)
{
    char w[65];
    int k = wrote_of(wl, f->path, w);
    if (in_signed(f->path, f->now)) return 0;
    if (!strcmp(f->now, f->before)) { if (k != 2) return 0; f->how = OWN_CONF_OTHER; return 1; }   /* changed by someone else, the baseline took it */
    f->how = k == 1 && !strcmp(w, f->now) ? (!f->now[0] ? OWN_CONF_GONE : !f->before[0] ? OWN_CONF_MADE : OWN_CONF_CHANGED) : OWN_CONF_OTHER;
    return 1;
}
int own_conf_look(struct own_conf *out)
{
    struct own_conf *c = kzalloc(sizeof *c);
    char (*r)[160] = kmalloc(OWN_CONF_MAX * sizeof *r), p[400];
    int rc = c && r ? list_read(own_conf_dir, c) : -ENOMEM;
    memset(out, 0, sizeof *out);
    if (rc || !c->have) { kmfree(c); kmfree(r); return rc; }
    char *wl = wrote_read();
    out->have = 1;
    out->since = c->since;
    for (int i = 0; i < c->nfile && out->nfile < OWN_CONF_MAX; i++) {
        struct own_conf_file f = c->file[i];
        ksnprintf(p, sizeof p, "%s/%s", own_conf_etc, f.path);
        if (sha_file(p, f.now) || !judge(&f, wl ? wl : "")) continue;
        out->nother += f.how == OWN_CONF_OTHER;
        out->file[out->nfile++] = f;
    }
    int n = walk("", r, 0, 0);
    for (int i = 0; i < n && out->nfile < OWN_CONF_MAX; i++) {
        int known = 0;
        for (int k = 0; k < c->nfile && !known; k++) known = !strcmp(c->file[k].path, r[i]);
        if (known) continue;
        struct own_conf_file *f = &out->file[out->nfile];
        memset(f, 0, sizeof *f);
        strlcpy(f->path, r[i], sizeof f->path);
        ksnprintf(p, sizeof p, "%s/%s", own_conf_etc, r[i]);
        if (sha_file(p, f->now) || !f->now[0] || !judge(f, wl ? wl : "")) continue;
        out->nother += f->how == OWN_CONF_OTHER;
        out->nfile++;
    }
    kmfree(wl);
    kmfree(c);
    kmfree(r);
    return out->nfile - out->nother;
}

int own_conf_back(const struct own_conf *c, const char *keep, own_prog p, char *why, size_t cap)
{
    char d[300], a[400], b[400], say[220];
    struct own_conf *k = kzalloc(sizeof *k);
    int bad = 0, done = 0;
    if (!k) return -ENOMEM;
    ksnprintf(d, sizeof d, "%s/conf-now", keep);
    int rc = vfs_mkdir_p(d, 0700);
    if (rc && rc != -EEXIST) { kmfree(k); ksnprintf(why, cap, "the copy for taking it back could not be made (%s)", kstrerror(rc)); return rc; }
    k->since = c->since;
    k->have = 1;
    for (int i = 0; i < c->nfile; i++) {                     /* first the copy of all of them: without it nothing is changed */
        const struct own_conf_file *f = &c->file[i];
        if (f->how == OWN_CONF_OTHER) continue;              /* somebody else's: left as it is */
        struct own_conf_file *e = &k->file[k->nfile++];
        *e = *f;
        e->n = i + 1;
        if (!f->now[0]) continue;
        ksnprintf(a, sizeof a, "%s/%s", own_conf_etc, f->path);
        ksnprintf(b, sizeof b, "%s/%d", d, e->n);
        if ((rc = copy_file(a, b, 0600))) { ksnprintf(why, cap, "%s could not be kept (%s)", a, kstrerror(rc)); kmfree(k); return rc; }
    }
    if ((rc = list_write(d, k, 1))) { ksnprintf(why, cap, "the copy for taking it back could not be written (%s)", kstrerror(rc)); kmfree(k); return rc; }
    for (int i = 0; i < c->nfile; i++) {
        const struct own_conf_file *f = &c->file[i];
        struct vfs_stat st;
        ksnprintf(a, sizeof a, "%s/%s", own_conf_etc, f->path);
        if (f->how == OWN_CONF_OTHER) { klog(KLOG_NOTICE, "own: settings file %s was changed by someone else since: left as it is", a); continue; }
        ksnprintf(say, sizeof say, "Putting back %.180s", a);
        if (p) p(-1, say);
        if (!f->before[0]) { int e = dv_unlink(a); rc = e == -ENOENT ? 0 : e; }
        else {
            char dir[300];
            strlcpy(dir, a, sizeof dir);
            char *sl = strrchr(dir, '/');
            if (sl) { *sl = 0; vfs_mkdir_p(dir, 0755); }
            ksnprintf(b, sizeof b, "%s/%d", own_conf_dir, f->n);
            uint32_t mode = !vfs_lstat(a, &st) ? st.mode & 07777 : 0644;
            char h[65];
            rc = sha_file(b, h);
            if (!rc && strcmp(h, f->before)) rc = -EBADMSG;  /* the kept bytes are not what they were */
            if (!rc) rc = copy_file(b, a, mode);
        }
        klog(rc ? KLOG_ERR : KLOG_NOTICE, "own: settings file %s %s: %s", a, f->before[0] ? "is as it was before DeviBuilder" : "is gone again", rc ? kstrerror(rc) : "done");
        if (rc) { if (!bad) ksnprintf(why, cap, "%s could not be put back (%s)", a, kstrerror(rc)); bad = rc; }
        else done++;
    }
    kmfree(k);
    return bad ? bad : done;
}

int own_conf_redo(const char *keep, own_prog p, char *why, size_t cap)
{
    struct own_conf *k = kzalloc(sizeof *k);
    char d[300], a[400], b[400], say[220];
    int bad = 0, done = 0;
    if (!k) return -ENOMEM;
    ksnprintf(d, sizeof d, "%s/conf-now", keep);
    int rc = list_read(d, k);                                /* its "before" is what the undo found */
    for (int i = 0; !rc && i < k->nfile; i++) {
        const struct own_conf_file *f = &k->file[i];
        struct vfs_stat st;
        ksnprintf(a, sizeof a, "%s/%s", own_conf_etc, f->path);
        ksnprintf(say, sizeof say, "Putting in again %.180s", a);
        if (p) p(-1, say);
        if (!f->before[0]) { int e = dv_unlink(a); rc = e == -ENOENT ? 0 : e; }
        else {
            ksnprintf(b, sizeof b, "%s/%d", d, f->n);
            char h[65];
            rc = sha_file(b, h);
            if (!rc && strcmp(h, f->before)) rc = -EBADMSG;
            if (!rc) rc = copy_file(b, a, !vfs_lstat(a, &st) ? st.mode & 07777 : 0644);
        }
        klog(rc ? KLOG_ERR : KLOG_NOTICE, "own: settings file %s is as DeviBuilder's change left it: %s", a, rc ? kstrerror(rc) : "done");
        if (rc) { if (!bad) ksnprintf(why, cap, "%s could not be put in again (%s)", a, kstrerror(rc)); bad = rc; rc = 0; }
        else done++;
    }
    if (rc) ksnprintf(why, cap, "the copy of the settings is damaged (%s)", kstrerror(rc));
    ksnprintf(d, sizeof d, "%s/conf", keep);                 /* the baseline comes back: a later undo still knows how they were before */
    struct vfs_stat st;
    if (!rc && !vfs_lstat(d, &st) && vfs_lstat(own_conf_dir, &st)) {
        int e = own_copy_tree(d, own_conf_dir);
        if (e && !bad) { ksnprintf(why, cap, "the settings as they were before could not be kept again (%s)", kstrerror(e)); bad = e; }
    }
    kmfree(k);
    return rc ? rc : bad ? bad : done;
}
