/* own.c -- the owner's own builds of DeviOS's parts go in and come out again (own.h).
 *
 * ONE WAY FOR ALL OF IT: go_to(set) brings every file that any set of the record names to what `set` has of it, or to DeviOS's original.  What is
 * right already is left alone, what neither DeviOS nor this record put there too (an update was here).  So it can be cut off anywhere and simply
 * be done again: own_put, own_back, own_all_back and the start after a power cut all end in it.  The record is written BEFORE files move:
 * `now` is where it goes, `trial` what may still lie about.
 * A file that is replaced is moved to own/old, not deleted: programs that run have their pages from it.  The next start empties that folder. */
#include "own.h"
#include "dvsys.h"
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "vfs.h"
#include "tls.h"
#include "devupd.h"

#ifndef ESTALE
#define ESTALE 116
#endif
#define OWN_OLD   OWN_DIR "/old"
#define SAY(...)  klog(KLOG_NOTICE, "own: " __VA_ARGS__)

int own_have_lock;                                           /* the caller has the updater's lock already (dv-software) */
int own_restart;                                             /* own_updated: DeviOS's core waits in the other slot */
char own_not_live[400];                                      /* go_to: add-ons whose file went back but that run on as they were until the restart */

/* ------------------------------------------------------------ the kernel */
static int dev = -1, held;

static int put_all(const void *p, size_t n)
{
    for (const char *s = p; n; ) {
        long w = dv_write(dev, s, n);
        if (w <= 0) return w < 0 ? (int)w : -EIO;
        s += w;
        n -= (size_t)w;
    }
    return 0;
}
/* a request in up to three pieces; out: its answer (kmfree) */
static int req3(uint32_t op, const void *a, size_t an, const void *b, size_t bn, const void *c, size_t cn, char **out, size_t *on)
{
    struct dvupd_hdr h = { op, (uint32_t)(an + bn + cn) };
    struct dvupd_rep r = { -EIO, 0 };
    if (out) *out = 0;
    if (dev < 0) dev = dv_open(DVUPD_PATH, 02 | DV_O_CLOEXEC, 0);
    if (dev < 0) return -ENODEV;
    int rc = put_all(&h, sizeof h);
    if (!rc && an) rc = put_all(a, an);
    if (!rc && bn) rc = put_all(b, bn);
    if (!rc && cn) rc = put_all(c, cn);
    if (!rc && dv_read(dev, &r, sizeof r) != (long)sizeof r) rc = -EIO;
    if (rc) { dv_close(dev); dev = -1; held = 0; return rc; }
    char *t = kmalloc((size_t)r.len + 1);
    size_t got = 0;
    for (long k; t && got < r.len && (k = dv_read(dev, t + got, r.len - got)) > 0; ) got += (size_t)k;
    if (t) t[got] = 0;
    if (on) *on = got;
    if (out) *out = t;
    else kmfree(t);
    return r.rc;
}
static int req(uint32_t op, const void *a, size_t an, const void *b, size_t bn, char *why, size_t cap)
{
    char *o = 0;
    int rc = req3(op, a, an, b, bn, 0, 0, &o, 0);
    if (rc < 0 && why) ksnprintf(why, cap, "%s", o && o[0] ? o : kstrerror(rc));
    kmfree(o);
    return rc;
}
static int req_s(uint32_t op, const char *s) { return req(op, s, strlen(s) + 1, 0, 0, 0, 0); }

static int lock(char *why, size_t cap)
{
    if (own_have_lock || held) return 0;
    int rc = -EBUSY;
    for (int i = 0; i < 40 && rc == -EBUSY; i++) {
        if (i) dv_sleep_ms(250);
        rc = req(DVU_LOCK, 0, 0, 0, 0, 0, 0);
    }
    if (rc == -ENODEV) return 0;                             /* no update.ko in this start: no update either */
    if (rc < 0) { ksnprintf(why, cap, rc == -EBUSY ? "an update is running; try again when it has ended" : "%s", kstrerror(rc)); return rc; }
    held = 1;
    return 0;
}
static void unlock(void)
{
    if (held) req(DVU_UNLOCK, 0, 0, 0, 0, 0, 0);
    held = 0;
}

/* ------------------------------------------------------------ files */
static void sync_all(void) { dv_syscall(162, 0, 0, 0, 0, 0, 0); }

/* from's bytes to `to` (0: only read), its SHA in hex.  Synced */
static int copy(const char *from, const char *to, char sha[65])
{
    static uint8_t b[128 * 1024];
    struct sha256_ctx s;
    uint8_t h[32];
    int in = dv_open(from, DV_O_CLOEXEC, 0), out = -1;
    long rc = in < 0 ? in : 0, k;
    if (!rc && to && (out = dv_open(to, DV_O_WRONLY | DV_O_CREAT | DV_O_TRUNC | DV_O_CLOEXEC, 0600)) < 0) rc = out;
    sha256_init(&s);
    while (!rc && (k = dv_read(in, b, sizeof b)) != 0) {
        if (k == -EINTR) continue;
        if (k < 0) { rc = k; break; }
        sha256_update(&s, b, (size_t)k);
        for (long at = 0; to && !rc && at < k; ) {
            long w = dv_write(out, b + at, (size_t)(k - at));
            if (w == -EINTR) continue;
            if (w <= 0) rc = w ? w : -ENOSPC;
            else at += w;
        }
    }
    if (out >= 0) {
        long e = dv_syscall(74, out, 0, 0, 0, 0, 0);
        dv_close(out);
        if (!rc) rc = e;
    }
    if (in >= 0) dv_close(in);
    sha256_final(&s, h);
    for (int i = 0; i < 32; i++) ksnprintf(sha + 2 * i, 3, "%02x", h[i]);
    if (rc) sha[0] = 0;
    return (int)rc;
}
/* "": there is none */
static int sha_of(const char *path, char sha[65])
{
    struct vfs_stat st;
    sha[0] = 0;
    if (vfs_lstat(path, &st)) return 0;
    return copy(path, 0, sha);
}
static int copy_right(const char *from, const char *to, const char *want)       /* `to` is there whole and is `want`, or not there */
{
    char h[65];
    int rc = copy(from, to, h);
    if (!rc && strcmp(h, want)) rc = -EBADMSG;
    if (rc) dv_unlink(to);
    return rc;
}

static int names(const char *dir, void (*fn)(const char *dir, const char *name))
{
    int e = 0, n = 0;
    char (*l)[72] = kmalloc(1024 * sizeof *l);
    vfs_file *d = l ? vfs_open(dir, O_RDONLY | O_DIRECTORY, 0, &e) : 0;
    struct vfs_dirent de;
    while (d && n < 1024 && vfs_readdir(d, &de) == 1) if (strcmp(de.name, ".") && strcmp(de.name, "..") && strlen(de.name) < 72) strlcpy(l[n++], de.name, 72);
    if (d) vfs_close(d);
    for (int i = 0; i < n; i++) fn(dir, l[i]);               /* the folder is closed: they may delete */
    kmfree(l);
    return n;
}
static void rm_tree(const char *dir, const char *name)
{
    char p[300];
    struct vfs_stat st;
    ksnprintf(p, sizeof p, "%s/%s", dir, name);
    if (!vfs_lstat(p, &st) && S_ISDIR(st.mode)) { names(p, rm_tree); vfs_rmdir(p); }
    else dv_unlink(p);
}

static void away(const char *path)                           /* the running file keeps its place on the disk */
{
    static int n;
    char to[120];
    vfs_mkdir_p(OWN_OLD, 0700);
    ksnprintf(to, sizeof to, OWN_OLD "/%d.%llu.%d", dv_getpid(), (unsigned long long)clock_ms(), n++);
    if (dv_rename(path, to)) dv_unlink(path);
}
/* path becomes from's bytes, which must be `want`; "" : it goes */
static int put(const char *path, const char *from, const char *want, int kind)
{
    char tmp[240], dir[200];
    struct vfs_stat st;
    int there = !vfs_lstat(path, &st);
    if (!want[0]) { if (there) away(path); return 0; }
    strlcpy(dir, path, sizeof dir);
    char *sl = strrchr(dir, '/');
    *sl = 0;
    if (dir[0]) vfs_mkdir_p(dir, 0755);
    ksnprintf(tmp, sizeof tmp, "%s/.%s.own", dir, sl + 1);
    int rc = copy_right(from, tmp, want);
    if (!rc) rc = (int)dv_syscall(90 /* chmod */, (long)tmp, kind == OWN_PROGRAM ? 0755 : 0644, 0, 0, 0, 0);
    if (!rc && there) away(path);                            /* cut off here, the file is missing: the start after it puts it back */
    if (!rc) rc = dv_rename(tmp, path);
    return rc;
}

static void set_dir(int id, char *p, size_t cap) { ksnprintf(p, cap, OWN_SETS "/%d", id); }
static void set_file(const struct own_set *s, int i, char *p, size_t cap) { ksnprintf(p, cap, OWN_SETS "/%d/%d", s->id, i + 1); }

/* ------------------------------------------------------------ what runs */
/* pids whose program is path (/bin is a link to /usr/bin) */
static int pids_of(const char *path, int *pid, int most)
{
    void *d = 0;
    size_t len = 0;
    int n = 0;
    char p[40], x[200];
    const char *q = !strncmp(path, "/usr/bin/", 9) ? path + 4 : path;
    size_t l = strlen(q);
    if (vfs_read_all("/proc/procs", &d, &len, 1u << 20) || !d) return 0;
    for (char *s = d; s && *s && n < most; s = strchr(s, '\n'), s = s ? s + 1 : 0) {
        long id = kstrtol(s, 0, 10);
        if (id <= 1) continue;
        ksnprintf(p, sizeof p, "/proc/%ld/exe", id);
        long k = dv_syscall(89, (long)p, (long)x, sizeof x - 1, 0, 0, 0);
        if (k <= 0) continue;
        x[k] = 0;
        const char *e = !strncmp(x, "/usr/bin/", 9) ? x + 4 : x;
        if (!strncmp(e, q, l) && (!e[l] || e[l] == ' ')) pid[n++] = (int)id;
    }
    kmfree(d);
    return n;
}

/* the desktop's name of a program (its .desktop file); hidden: one that nobody opens (the shell, the compositor).  1: it has one */
static char app_want[160], app_id[50];
static int app_hidden;
static void app_look(const char *dir, const char *name)
{
    char p[200];
    void *d = 0;
    size_t n = 0, l = strlen(name), k = strlen(app_want);
    if (app_id[0] || l < 9 || l - 8 >= sizeof app_id - 2 || strcmp(name + l - 8, ".desktop")) return;
    ksnprintf(p, sizeof p, "%s/%s", dir, name);
    if (vfs_read_all(p, &d, &n, 65536) || !d) return;
    char *x = strstr(d, "\nExec=");
    if (x && !strncmp(x + 6, app_want, k) && (x[6 + k] <= ' ')) {
        memcpy(app_id, name, l - 8);
        app_id[l - 8] = 0;
        app_hidden = strstr(d, "\nNoDisplay=true") != 0;
    }
    kmfree(d);
}
static int app_of(const char *path)
{
    app_id[0] = 0;
    app_hidden = 0;
    strlcpy(app_want, path, sizeof app_want);
    names("/usr/share/applications", app_look);
    return app_id[0] != 0;
}
/* it runs all the time: when it is gone, it broke */
static int always(const char *path)
{
    if (strncmp(path, "/usr/bin/dv-", 12) || !strcmp(path, OWN_KEEPER) || !strcmp(path, "/usr/bin/dv-recovery")) return 0;
    return !app_of(path) || app_hidden;
}

/* no desktop to start things in: before it (own_start), or Recovery has the screen */
static int no_desktop;
static int in_recovery(void)
{
    void *d = 0;
    size_t n = 0;
    int is = !vfs_read_all("/proc/recovery", &d, &n, 4096) && d && strstr(d, "mode recovery") != 0;
    kmfree(d);
    return is;
}

/* a new file of a program that runs: it starts anew */
static void start_anew(const char *path)
{
    int pid[32], n = pids_of(path, pid, 16);
    char b[160];
    if (!strcmp(path, OWN_KEEPER)) return;                   /* DeviBuilder's two do that themselves */
    if (!n) {                                                /* the shell or the compositor, and it ended too often: nobody starts it any more */
        if (!always(path) || !app_id[0]) return;
        size_t l = strlen(app_id) + 1;
        app_id[l] = 0;
        SAY("%s is started: %d", path, req(DVU_LAUNCH, app_id, l + 1, 0, 0, 0, 0));
        return;
    }
    if (app_of(path)) {
        size_t o = (size_t)ksnprintf(b, sizeof b, "%s", app_id) + 1;
        o += (size_t)ksnprintf(b + o, sizeof b - o, "own") + 1;
        o += (size_t)ksnprintf(b + o, sizeof b - o, "own") + 1;
        int rc = req(DVU_APP_RESTART, b, o, 0, 0, 0, 0);
        SAY("%s starts anew: %s", path, rc ? kstrerror(rc) : "asked");
        /* the compositor says busy while windows are open.  The owner clicked, and the card said that programs' windows close */
        if (rc == -EBUSY) {
            for (int i = 0; i < n; i++) dv_kill(pid[i], 15);
            for (int k = 0; k < 20 && pids_of(path, pid + 16, 1) && pid[16] == pid[0]; k++) dv_sleep_ms(100);
            if (pids_of(path, pid + 16, 1) && pid[16] == pid[0]) dv_kill(pid[0], 9);       /* it hangs */
        }
    } else if (!strcmp(path, "/usr/bin/dv-software")) for (int i = 0; i < n; i++) dv_kill(pid[i], 15);
    /* the daemons (dv-session, dv-netd ...): svc.c sees the new file by itself, within 13 s; anything else: the next one that is started */
}

/* ------------------------------------------------------------ the slots, the live patch */
/* /proc/bootslot: this start: 1 and the id of the slot it came from; try_: it is on its one try; armed: the id of the slot the next start tries */
static int slots(char id[24], int *try_, char armed[24])
{
    void *d = 0;
    size_t n = 0;
    char me = '-', t = '-', st[16] = "";
    if (id) id[0] = 0;
    if (armed) armed[0] = 0;
    if (try_) *try_ = 0;
    if (vfs_read_all("/proc/bootslot", &d, &n, 4096) || !d) return 0;
    for (char *l = d, *e; l && *l; l = e ? e + 1 : 0) {
        if ((e = strchr(l, '\n'))) *e = 0;
        if (!strncmp(l, "this ", 5)) { me = l[5]; if (try_) *try_ = !strcmp(l + 7, "try"); }
        if (!strncmp(l, "block valid ", 12)) { t = l[14]; for (int i = 0; l[16 + i] > ' ' && i < 15; i++) { st[i] = l[16 + i]; st[i + 1] = 0; } }
        if (!strncmp(l, "slot ", 5)) {
            char *b = strrchr(l, ' ');
            if (id && l[5] == me && b) strlcpy(id, b + 1, 24);
            if (armed && l[5] == t && b && !strcmp(st, "armed")) strlcpy(armed, b + 1, 24);
        }
    }
    kmfree(d);
    return me != '-';
}
int own_core(char *id, size_t cap)
{
    char i[24];
    slots(i, 0, 0);
    if (id && cap) strlcpy(id, i, cap);
    if (!strncmp(i, "own-", 4) || !strncmp(i, "kept-", 5)) return 1;
    void *d = 0;
    size_t n = 0;
    int own = !vfs_read_all("/proc/livepatch", &d, &n, 1u << 20) && d && strstr(d, " -> own") != 0;
    kmfree(d);
    return own;
}
static struct own_file *core_file(struct own_set *s, int *at)
{
    for (int i = 0; s && i < s->nfile; i++) if (s->file[i].kind == OWN_CORE) { *at = i; return &s->file[i]; }
    return 0;
}
/* set s's core when `was` has another one or none.  The one that runs already needs no slot, no try and no restart */
static struct own_file *core_new(struct own_set *s, struct own_set *was, int *at)
{
    int k;
    struct own_file *f = core_file(s, at), *w = core_file(was, &k);
    return f && w && !strcmp(f->sha, w->sha) ? 0 : f;
}
/* the core of set s (0: DeviOS's) into the other slot, for one try at the next start.  id0: "own": only a click keeps it; "kept": as any core */
static int core_to_slot(struct own_set *s, const char *id0, char *why, size_t cap)
{
    char p[120], id[24], h[65], *o = 0;
    void *d = 0;
    size_t n = 0;
    int at = 0;
    struct own_file *f = core_file(s, &at);
    if (f) { set_file(s, at, p, sizeof p); ksnprintf(id, sizeof id, "%s-%d", id0, s->id); }
    else {
        void *r = 0;
        strlcpy(p, "/boot/kernel.bin", sizeof p);
        strlcpy(id, "devios", sizeof id);
        if (!vfs_read_all("/etc/devios-release", &r, &n, 4096) && r) {
            char *b = strstr(r, "build=");
            for (int i = 0; b && b[6 + i] > ' ' && i < 16; i++) { id[i] = b[6 + i]; id[i + 1] = 0; }
        }
        kmfree(r);
    }
    int rc = f ? copy(p, 0, h) : 0;
    if (!rc && f && strcmp(h, f->sha)) rc = -EBADMSG;
    if (!rc) rc = vfs_read_all(p, &d, &n, 16u << 20);
    if (rc) { ksnprintf(why, cap, "the core %s cannot be read (%s)", p, kstrerror(rc)); return rc; }
    uint64_t len = n;
    rc = req3(DVU_SLOT_WRITE, &len, sizeof len, id, strlen(id) + 1, d, n, &o, 0);
    if (rc < 0) ksnprintf(why, cap, "the core could not be written: %s", o && o[0] ? o : kstrerror(rc));
    else SAY("the core %s is in the other slot: the next start tries it", id);
    kmfree(o);
    kmfree(d);
    return rc < 0 ? rc : 0;
}

/* set G's live patch of the core: "own<G>" is what it makes (dvpatch --to) */
static int patched(int g)
{
    char w[24];
    void *d = 0;
    size_t n = 0, l = (size_t)ksnprintf(w, sizeof w, " -> own%d", g);
    int on = 0;
    if (vfs_read_all("/proc/livepatch", &d, &n, 1u << 20) || !d) return 0;
    for (char *p = d; !on && (p = strstr(p, w)) != 0; p += l) on = p[l] < '0' || p[l] > '9';
    for (char *p = d; !on && (p = strstr(p, " -> own")) != 0; p += 7) on = p[7] < '0' || p[7] > '9';        /* the kit gives it no number */
    kmfree(d);
    return on;
}
static int patch_in(int g, char *why, size_t cap)
{
    char b[100];
    int32_t how = 4;                                         /* LP_NOWAIT, and not LP_TRUSTED: the kernel's second list answers for it */
    memcpy(b, &how, 4);
    ksnprintf(b + 4, sizeof b - 4, OWN_SETS "/%d/to.dvlp", g);
    int rc = req(DVU_LP_APPLY, b, 4 + strlen(b + 4) + 1, 0, 0, why, cap);
    SAY("the live patch of set %d: %s", g, rc ? why : "in");
    return rc;
}
static int patch_out(void)
{
    int fd = dv_open("/proc/livepatch", DV_O_CLOEXEC | 02, 0);
    long rc = fd < 0 ? fd : dv_write(fd, "revert", 6);
    if (fd >= 0) dv_close(fd);
    SAY("the live patch goes out: %s", rc < 0 ? kstrerror((int)rc) : "done");
    return rc < 0 ? (int)rc : 0;
}
static int has_patch(int g)
{
    char p[80];
    struct vfs_stat st;
    ksnprintf(p, sizeof p, OWN_SETS "/%d/to.dvlp", g);
    return !vfs_stat(p, &st) && st.size > 0;
}

/* ------------------------------------------------------------ the second list */
static int allow_one(int set, int start, int kind, const char *path, const char *sha, char *why, size_t cap)
{
    struct own_allow a;
    memset(&a, 0, sizeof a);
    a.size = sizeof a;
    a.kind = (uint32_t)kind;
    a.set = (uint32_t)set;
    a.start = (uint32_t)start;
    for (int i = 0; i < 32; i++) {
        int hi = sha[2 * i], lo = sha[2 * i + 1];
        a.sha[i] = (uint8_t)((hi <= '9' ? hi - '0' : hi - 'a' + 10) << 4 | (lo <= '9' ? lo - '0' : lo - 'a' + 10));
    }
    strlcpy(a.path, path, sizeof a.path);
    return req(DVU_OWN_ALLOW, &a, sizeof a, 0, 0, why, cap);
}
static int allow(struct own_set *s, int start, char *why, size_t cap)
{
    int rc = 0;
    for (int i = 0; i < s->nfile && !rc; i++) if (s->file[i].kind == OWN_ADDON) rc = allow_one(s->id, start, OWN_ADDON, s->file[i].path, s->file[i].sha, why, cap);
    if (!rc && start != OWN_START_ANY && has_patch(s->id)) {
        char p[80], h[65];
        ksnprintf(p, sizeof p, OWN_SETS "/%d/to.dvlp", s->id);
        if (!(rc = copy(p, 0, h))) rc = allow_one(s->id, start, OWN_CORE, p, h, why, cap);
    }
    return rc < 0 ? rc : 0;
}
static void drop(int set)
{
    char b[5];
    int32_t s = set;
    memcpy(b, &s, 4);
    b[4] = 0;
    req(DVU_OWN_DROP, b, 5, 0, 0, 0, 0);
}

/* ------------------------------------------------------------ the one way */
static struct own_file *in_set(struct own_set *s, const char *path, int *at)
{
    for (int i = 0; s && i < s->nfile; i++) if (!strcmp(s->file[i].path, path)) { if (at) *at = i; return &s->file[i]; }
    return 0;
}
/* is `sha` what DeviOS or a set of the record has at path? */
static int known(struct own *o, const char *path, const char *sha)
{
    for (int i = 0; i < o->nset; i++) {
        struct own_file *f = in_set(&o->set[i], path, 0);
        if (f && (!strcmp(sha, f->orig) || !strcmp(sha, f->sha))) return 1;
    }
    return !sha[0];                                          /* missing: a power cut between the two renames of put() */
}

/* everything as set T (0: DeviOS) has it.  live: what runs changes too.  -errno and why; what could be done is done */
static int go_to(struct own *o, int T, int live, own_prog p, char *why, size_t cap)
{
    struct own_set *t = own_set_of(o, T);
    int bad = 0, nch = 0, total = 0;
    const char **ch = kcalloc(OWN_MAXSET * OWN_MAXFILE, sizeof *ch);
    if (no_desktop || in_recovery()) live = 0;
    uint8_t *kind = kzalloc(OWN_MAXSET * OWN_MAXFILE);
    if (!ch || !kind) { kmfree(ch); kmfree(kind); strlcpy(why, "out of memory", cap); return -ENOMEM; }
    for (int i = 0; i < o->nset; i++) for (int j = 0; j < o->set[i].nfile; j++) {
        struct own_file *f = &o->set[i].file[j], *w;
        char cur[65], from[160], say[200];
        int at = 0, seen = 0;
        if (f->kind == OWN_CORE || (f->flags & OWN_F_WINDOW)) continue;
        for (int k = 0; k < i && !seen; k++) seen = in_set(&o->set[k], f->path, 0) != 0;
        if (seen) continue;
        total++;
        w = in_set(t, f->path, &at);
        const char *want = w ? w->sha : f->orig;
        int rc = sha_of(f->path, cur);
        if (!rc && !strcmp(cur, want)) continue;
        if (!rc && !known(o, f->path, cur)) { SAY("%s is not ours: left alone", f->path); continue; }
        if (w) set_file(t, at, from, sizeof from);
        else ksnprintf(from, sizeof from, OWN_ORIG "/%s", want);
        ksnprintf(say, sizeof say, "%s %s", w ? "Putting in" : "Putting back", f->path);
        if (p) p(-1, say);
        rc = put(f->path, from, want, f->kind);
        klog(rc ? KLOG_ERR : KLOG_NOTICE, "own: %s %s: %s", f->path, w ? "is the owner's own" : want[0] ? "is DeviOS's again" : "is gone again",
             rc ? kstrerror(rc) : "done");
        if (rc) { if (!bad) ksnprintf(why, cap, "%s could not be written (%s)", f->path, kstrerror(rc)); bad = rc; continue; }
        ch[nch] = f->path;
        kind[nch++] = (uint8_t)f->kind;
    }
    sync_all();
    for (int i = 0; i < nch; i++) if (kind[i] == OWN_ADDON) {
        int rc = req_s(DVU_MOD_UPDATE, ch[i]);
        SAY("%s: the loader says %d", ch[i], rc);
        if (rc && !bad && T && t && o->trial == T) { ksnprintf(why, cap, rc == -EBUSY ? "%s is in use now" : "%s did not start", ch[i]); bad = rc; }
        else if (rc && !T) {                                 /* the file is DeviOS's, the one that runs is not: say so, and that a restart is needed */
            const char *b = strrchr(ch[i], '/');
            if (own_not_live[0]) strlcat(own_not_live, ", ", sizeof own_not_live);
            strlcat(own_not_live, b ? b + 1 : ch[i], sizeof own_not_live);
            klog(KLOG_WARN, "own: %s is DeviOS's on the drive again, but the changed one runs on until the restart (the loader says %d)", ch[i], rc);
        }
    }
    for (int i = 0; i < nch && live && !bad; i++) if (kind[i] == OWN_PROGRAM) start_anew(ch[i]);
    SAY("set %d: %d of %d files changed", T, nch, total);
    kmfree(ch);
    kmfree(kind);
    return bad;
}

/* sets that nothing names go, with their bytes, their originals and their lines of the second list */
static struct own *keep_for;
static void old_set(const char *dir, const char *name)
{
    int id = (int)kstrtol(name, 0, 10);
    if (own_set_of(keep_for, id)) return;
    rm_tree(dir, name);
    if (id > 0) drop(id);
}
static void old_orig(const char *dir, const char *name)
{
    for (int i = 0; i < keep_for->nset; i++) for (int j = 0; j < keep_for->set[i].nfile; j++) if (!strcmp(keep_for->set[i].file[j].orig, name)) return;
    rm_tree(dir, name);
}
static void tidy(struct own *o)
{
    int k = 0;
    for (int i = 0; i < o->nset; i++) {
        int id = o->set[i].id;
        if (id != o->now && id != o->before && id != o->trial) continue;
        if (k != i) o->set[k] = o->set[i];
        k++;
    }
    for (int i = k; i < o->nset; i++) memset(&o->set[i], 0, sizeof o->set[i]);
    o->nset = k;
}
static void sweep(struct own *o)                             /* after the record is written */
{
    keep_for = o;
    names(OWN_SETS, old_set);
    names(OWN_ORIG, old_orig);
}

static int with(const struct own_set *s, int change)
{
    for (int i = 0; s && i < s->nwith; i++) if (s->with[i] == change) return 1;
    return 0;
}

/* the set on trial was given up or taken back already, and only waits for the restart */
static int over(struct own *o)
{
    struct own_set *t = own_set_of(o, o->trial);
    for (int i = 0; t && i < t->nwith; i++) {
        struct own_change *c = own_change_of(o, t->with[i]);
        if (c && (c->state == OWN_GIVEN_UP || c->state == OWN_TAKEN_BACK)) return 1;
    }
    return 0;
}

/* ------------------------------------------------------------ in */
/* who waits for the answer is dv-recovery (`dv-recovery own-watch G`): it has no window and nothing of DeviBuilder's */
static int watch_start(int g)
{
    char n[16];
    char *av[] = { "dv-recovery", "own-watch", n, 0 }, *ev[] = { "PATH=/usr/bin:/bin:/usr/sbin:/sbin", "HOME=/root", "USER=root", 0 };
    struct vfs_stat st;
    int s = 0, p[2];
    ksnprintf(n, sizeof n, "%d", g);
    if (vfs_stat("/usr/bin/dv-recovery", &st)) return -ENOENT;
    if (dv_pipe2(p, DV_O_CLOEXEC)) return -EMFILE;
    long pid = dv_syscall(57 /* fork */, 0, 0, 0, 0, 0, 0);
    if (pid < 0) { dv_close(p[0]); dv_close(p[1]); return (int)pid; }
    if (!pid) {                                              /* a child of nobody's: it lives on when the one who put it in does not */
        dv_syscall(112 /* setsid */, 0, 0, 0, 0, 0, 0);
        if (dv_syscall(57, 0, 0, 0, 0, 0, 0)) dv_exit_group(0);
        int nul = dv_open("/dev/null", 02, 0), lg = dv_open("/dev/applog", DV_O_WRONLY, 0);
        for (int i = 0; i < 3; i++) dv_syscall(33 /* dup2 */, !i ? nul : i == 1 ? p[1] : lg, i, 0, 0, 0, 0);
        dv_syscall(59 /* execve */, (long)"/usr/bin/dv-recovery", (long)av, (long)ev, 0, 0, 0);
        dv_exit_group(127);
    }
    dv_syscall(61 /* wait4 */, pid, (long)&s, 0, 0, 0, 0);
    dv_close(p[1]);
    struct dv_pollfd f = { p[0], DV_POLLIN, 0 };             /* it has seen what runs now (own_watch writes a byte): only then may anything start anew */
    char c;
    long k = dv_poll(&f, 1, 5000) > 0 ? dv_read(p[0], &c, 1) : 0;
    dv_close(p[0]);
    return k == 1 ? 0 : -EIO;
}

static int put_checks(struct own *o, struct own_set *s, char *why, size_t cap)
{
    struct own_set *now = own_set_of(o, o->now);
    char p[160], h[65], cur[65];
    if (!s->nfile && !o->now) { strlcpy(why, "there is nothing to put in", cap); return -EINVAL; }
    if (o->trial) { strlcpy(why, "another change is being tried", cap); return -EBUSY; }
    if (own_set_of(o, s->id) || s->id <= 0) return -EINVAL;
    if (own_abi_lost(s, why, cap) > 0) return -EPERM;       /* a new core that would refuse an installed driver (the keeper says it before the card) */
    vfs_mkdir_p(OWN_ORIG, 0700);
    for (int i = 0; i < s->nfile; i++) {
        struct own_file *f = &s->file[i], *n;
        if (f->kind < OWN_PROGRAM || f->kind > OWN_CORE) { ksnprintf(why, cap, "%s can not be put in from here", f->path); return -EPERM; }
        set_file(s, i, p, sizeof p);
        int rc = copy(p, 0, h);
        if (rc || strcmp(h, f->sha)) { ksnprintf(why, cap, "the new %s is not whole", f->path); return rc ? rc : -EBADMSG; }
        if (f->kind == OWN_CORE || (f->flags & OWN_F_WINDOW)) continue;
        if ((rc = sha_of(f->path, cur))) { ksnprintf(why, cap, "%s cannot be read (%s)", f->path, kstrerror(rc)); return rc; }
        n = in_set(now, f->path, 0);
        if (strcmp(cur, f->orig) && !(n && !strcmp(cur, n->sha) && !strcmp(n->orig, f->orig))) {
            ksnprintf(why, cap, "%s is not the one this was made from", f->path);
            return -ESTALE;
        }
        if (!f->orig[0]) continue;
        ksnprintf(p, sizeof p, OWN_ORIG "/%s", f->orig);
        if (!sha_of(p, h) && !strcmp(h, f->orig)) continue;  /* kept already, whole */
        char t[170];
        ksnprintf(t, sizeof t, OWN_ORIG "/%.60s.n", f->orig);
        rc = strcmp(cur, f->orig) ? -ENOENT : copy_right(f->path, t, f->orig);
        if (!rc) rc = dv_rename(t, p);
        if (rc) { ksnprintf(why, cap, "DeviOS's own %s could not be kept (%s)", f->path, kstrerror(rc)); return rc; }
    }
    return 0;
}

int own_put(struct own *o, struct own_set *s, own_prog p, char *why, size_t cap)
{
    int at = 0, rc = lock(why, cap), restart = 0;
    char w2[160] = "";
    why[0] = 0;
    if (rc) return rc;
    if (p) p(-1, "Keeping what is there now");
    if ((rc = put_checks(o, s, why, cap)) || o->nset >= OWN_MAXSET) { unlock(); return rc ? rc : -ENOSPC; }
    int core = core_new(s, own_set_of(o, o->now), &at) != 0, live = core && has_patch(s->id);
    o->set[o->nset++] = *s;
    s = &o->set[o->nset - 1];
    o->trial = s->id;
    int all_kept = 1;                                        /* one of several is taken back: what stays is built anew and tried, else nobody would be asked and the watch would undo it */
    for (int i = 0; i < s->nwith; i++) { struct own_change *c = own_change_of(o, s->with[i]); all_kept &= !c || c->state == OWN_KEPT; }
    for (int i = 0; i < s->nwith; i++) {
        struct own_change *c = own_change_of(o, s->with[i]);
        if (c && (all_kept || c->state != OWN_KEPT)) own_state_go(c, OWN_TRIED);
    }
    sync_all();
    if ((rc = own_write(o, why, cap))) {                     /* nothing has moved */
        o->trial = 0;
        tidy(o);
        unlock();
        return rc;
    }
    SAY("set %d goes in: %d file%s%s", s->id, s->nfile, s->nfile == 1 ? "" : "s", !core ? "" : live ? ", the core by a live patch" : ", the core with a restart");
    int w = 0;
    if (!core || live) {
        w = watch_start(s->id);                              /* before anything can break; it waits for our lock */
        if (w < 0) { ksnprintf(why, cap, "nobody could be asked to watch over it (%s)", kstrerror(w)); rc = w; }
    }
    if (!rc) rc = allow(s, core && !live ? OWN_START_TRY : OWN_START_NOW, why, cap);
    if (!rc && own_conf_snap && (w = own_conf_snap())) SAY("the settings could not be kept before it (%s): an undo of all will not know them", kstrerror(w));
    if (!rc) rc = go_to(o, s->id, 1, p, why, cap);
    if (!rc && core) {
        if (live) rc = patch_in(s->id, why, cap);
        else if (!(rc = core_to_slot(s, "own", why, cap))) restart = 1;
    }
    if (rc) {
        SAY("set %d did not go in: %s", s->id, why);
        own_back(o, o->now, OWN_GIVEN_UP, p, w2, sizeof w2);
        unlock();
        return rc;
    }
    unlock();
    return restart;
}

int own_kept(struct own *o, char *why, size_t cap)
{
    int at, rc = lock(why, cap), try_ = 0, restart = 0;
    char id[24], me[24];
    why[0] = 0;
    if (rc) return rc;
    struct own_set *s = own_set_of(o, o->trial), *was = own_set_of(o, o->now);
    if (!s) { unlock(); strlcpy(why, "nothing is being tried", cap); return -ENOENT; }
    if ((rc = allow(s, OWN_START_ANY, why, cap))) { unlock(); return rc; }
    if (core_new(s, was, &at)) {
        slots(id, &try_, 0);
        ksnprintf(me, sizeof me, "own-%d", s->id);
        if (patched(s->id)) rc = core_to_slot(s, "kept", why, cap);
        else if (try_ && !strcmp(id, me)) rc = req(DVU_OWN_CONFIRM, 0, 0, 0, 0, why, cap);
        else { strlcpy(why, "this core does not run", cap); rc = -EINVAL; }
        if (rc < 0) { unlock(); return rc; }
    } else if (!core_file(s, &at) && core_file(was, &at)) {  /* it had one, this has none: DeviOS's */
        if ((rc = core_to_slot(0, "", why, cap))) { unlock(); return rc; }
        restart = 1;
    }
    for (int i = 0; i < o->nchange; i++) {
        struct own_change *c = &o->change[i];
        if (with(s, c->id)) own_state_go(c, OWN_KEPT);
        else if (with(was, c->id)) own_state_go(c, OWN_TAKEN_BACK);
    }
    int b4 = o->before, now = o->now, g = s->id;
    o->before = o->now;
    o->now = s->id;
    o->trial = 0;
    if ((rc = own_write(o, why, cap))) { o->before = b4; o->now = now; o->trial = g; }       /* it is still being tried */
    else {
        tidy(o);
        if (!(rc = own_write(o, why, cap))) sweep(o);
        SAY("set %d is kept", o->now);
    }
    unlock();
    return rc ? rc : restart;
}

/* ------------------------------------------------------------ out */
int own_back(struct own *o, int to, int state, own_prog p, char *why, size_t cap)
{
    int at, had = held, rc = lock(why, cap), restart = 0, try_ = 0, wait = 0;
    char id[24], armed[24], me[24], w[160] = "";
    why[0] = 0;
    if (rc) return rc;
    struct own_set *t = own_set_of(o, o->trial), *now = own_set_of(o, o->now), *dst = own_set_of(o, to);
    if (to && !dst) { if (!had) unlock(); return -ENOENT; }
    slots(id, &try_, armed);
    if (t && core_new(t, now, &at)) {                        /* a core on trial */
        ksnprintf(me, sizeof me, "own-%d", t->id);
        if (patched(t->id) && patch_out()) restart = 1;
        if (!strcmp(armed, me)) req(DVU_SLOT_DISARM, 0, 0, 0, 0, 0, 0);
        if (!strcmp(id, me)) restart = wait = 1;             /* it runs: its files stay for it until the restart, which is the core before */
    }
    if (to != o->now && core_new(now, dst, &at)) {           /* a kept one: the one it goes back to is written, and tried once */
        ksnprintf(me, sizeof me, "kept-%d", now->id);
        if (!strcmp(armed, me)) {                            /* it runs as a live patch since this start: neither slot has to be written */
            req(DVU_SLOT_DISARM, 0, 0, 0, 0, 0, 0);
            if (patched(now->id) && patch_out()) restart = 1;
        } else {
            if ((rc = core_to_slot(dst, "kept", why, cap))) { if (!had) unlock(); return rc; }
            restart = 1;
        }
    }
    for (int i = 0; i < o->nchange; i++) {
        struct own_change *c = &o->change[i];
        int in_now = with(now, c->id), in_to = with(dst, c->id);
        if ((!with(t, c->id) && !in_now) || c->state == OWN_BEHIND || (!in_to && (c->state == OWN_GIVEN_UP || c->state == OWN_TAKEN_BACK))) continue;
        if (in_to) c->state = OWN_KEPT;                      /* as it stands in the set that runs */
        else if (own_state_go(c, state)) c->state = c->state == OWN_MADE ? OWN_MADE : state;
    }
    /* the record first: `now` is where it goes, `trial` what may still lie about */
    if (to != o->now) { if (!o->trial) o->trial = o->now; o->now = to; if (o->before == to) o->before = 0; }
    if ((rc = own_write(o, w, sizeof w))) SAY("%s", w);      /* go on: the files count */
    if (!wait) {
        rc = go_to(o, to, 1, p, why, cap);
        if (!rc) {
            int g = o->trial;
            o->trial = 0;
            struct own *all = o;
            tidy(all);
            rc = own_write(o, why, cap);
            if (!rc) sweep(o);
            else o->trial = g;
        }
    }
    SAY("back to set %d: %s%s", to, rc ? why : wait ? "at the next start" : "done", restart ? ", a restart is needed" : "");
    if (!had) unlock();
    return rc ? rc : restart;
}

int own_all_back(own_prog p, char *why, size_t cap)
{
    struct own *o = kzalloc(sizeof *o);
    char w[160], id[24];
    int core = own_core(id, sizeof id), try_ = 0, rc = o ? own_read(o, w, sizeof w) : -ENOMEM, restart = 0;
    why[0] = 0;
    own_not_live[0] = 0;
    slots(0, &try_, 0);
    if (rc == -EPROTO) {                                     /* damaged: by DeviOS's signed list */
        SAY("%s", w);
        if (p) p(-1, "The record is damaged: going by DeviOS's signed list");
        rc = own_repair ? own_repair(p, why, cap) : -ENOSYS;
        if (!own_repair) strlcpy(why, "the record of your own changes is damaged; Recovery can put DeviOS's files back", cap);
        if (!rc) { drop(0); dv_rename(own_record, OWN_DIR "/record.damaged"); restart = 1; }
    } else if (!rc) {
        o->before = 0;
        rc = own_back(o, 0, OWN_TAKEN_BACK, p, why, cap);
        if (rc == 1) { restart = 1; rc = 0; }
        if (rc < 0 && own_repair) {                          /* an original is missing: the packages have it */
            SAY("%s: going by the signed list", why);
            if (!(rc = own_repair(p, why, cap))) { o->now = o->trial = o->before = 0; tidy(o); own_write(o, w, sizeof w); }
        }
        if (!rc && !o->trial) drop(0);
    }
    /* the window of DeviBuilder's own: DeviOS's again (keeper.h, KP_DIR/which) */
    dv_unlink("/var/lib/devios/devibuilder/which");
    int slot = !strncmp(id, "own-", 4) || !strncmp(id, "kept-", 5);
    if (!rc && core && slot && try_) restart = 1;            /* on its try: the next start is the core before */
    else if (!rc && core && slot && !restart && !(rc = lock(why, cap))) {   /* a kept one, "own-N" too (it keeps its name): DeviOS's into the other slot */
        char armed[24];
        slots(0, 0, armed);
        if (!armed[0] && !(rc = core_to_slot(0, "", why, cap))) restart = 1;
        unlock();
    }
    sync_all();
    if (!rc && own_not_live[0]) restart = 1;                 /* the file is right, what runs is not yet */
    SAY("without the owner's own changes: %s", rc ? why : restart ? "done, at the next start" : "done");
    kmfree(o);
    return rc ? rc : restart;
}

/* ------------------------------------------------------------ the start of the computer */
int own_start(void)
{
    struct own *o = kzalloc(sizeof *o);
    char why[200], id[24], me[24];
    int at, try_ = 0, rc = o ? own_read(o, why, sizeof why) : -ENOMEM;
    names(OWN_OLD, rm_tree);                                 /* nothing runs from there now */
    no_desktop = 1;
    if (rc) { SAY("%s", rc == -ENOMEM ? "out of memory" : why); kmfree(o); return rc == -EPROTO ? 0 : rc; }
    struct own_set *t = own_set_of(o, o->trial);
    if (!t) { kmfree(o); return 0; }
    int wanted = !over(o);
    slots(id, &try_, 0);
    ksnprintf(me, sizeof me, "own-%d", t->id);
    if (core_new(t, own_set_of(o, o->now), &at) && try_ && !strcmp(id, me)) {
        if (wanted) {
            for (int i = 0; i < t->nwith; i++) { struct own_change *c = own_change_of(o, t->with[i]); if (c && c->state == OWN_TRIED) c->state = OWN_ASKING; }
            own_write(o, why, sizeof why);
            int w = watch_start(t->id);
            SAY("the core of set %d runs on its try; %s", t->id, w < 0 ? "nobody watches" : "the owner is asked");
            kmfree(o);
            return 0;
        }
    }
    SAY("set %d was on trial when the computer stopped: it is given up", t->id);
    rc = own_back(o, o->now, wanted ? OWN_GIVEN_UP : OWN_TAKEN_BACK, 0, why, sizeof why);
    kmfree(o);
    return rc < 0 ? 1 : 0;
}

/* ------------------------------------------------------------ the one who waits */
static void tell(const char *title, const char *body)
{
    char b[400];
    int32_t icon = 18;                                       /* UI_ICON_WARNING */
    memcpy(b, &icon, 4);
    size_t o = 4 + (size_t)ksnprintf(b + 4, 100, "%s", title) + 1;
    o += (size_t)ksnprintf(b + o, sizeof b - o, "%s", body) + 1;
    req(DVU_NOTIFY, b, o, 0, 0, 0, 0);
}
/* after this set went in, did the kernel's log say that one of its add-ons crashed or did not start? */
static int addon_broke(const struct own_set *s, char *why, size_t cap)
{
    void *d = 0;
    size_t n = 0;
    char m[64], a[80], b[80];
    int broke = 0;
    if (vfs_read_all("/proc/kmsg", &d, &n, 1u << 20) || !d) return 0;
    ksnprintf(m, sizeof m, "own: set %d goes in", s->id);
    char *from = 0;
    for (char *q = d; (q = strstr(q, m)) != 0; q++) from = q;
    for (int i = 0; from && i < s->nfile && !broke; i++) {
        if (s->file[i].kind != OWN_ADDON) continue;
        const char *nm = strrchr(s->file[i].path, '/') + 1;
        int l = (int)strlen(nm) - 3;
        ksnprintf(a, sizeof a, "module: %.*s crashed", l, nm);
        ksnprintf(b, sizeof b, "module: FAILED %.*s:", l, nm);
        if (strstr(from, a) || strstr(from, b)) { ksnprintf(why, cap, "the add-on %.*s crashed", l, nm); broke = 1; }
    }
    kmfree(d);
    return broke;
}

/* the two that make the screen say in the kernel's log when they have drawn; a hung one would never */
static int drew(const char *path, int pid)
{
    void *d = 0;
    size_t n = 0;
    char m[64];
    int comp = !strcmp(path, "/usr/bin/dv-compositor"), is = 0;
    if (!comp && strcmp(path, "/usr/bin/dv-shell")) return 1;
    if (vfs_read_all("/proc/kmsg", &d, &n, 1u << 20) || !d) return 1;
    ksnprintf(m, sizeof m, comp ? "(dv-compositor pid %d)" : " pid %d", pid);
    for (char *p = d; !is && (p = strstr(p, comp ? "kdisp: the desktop is back" : "shell: desktop up")) != 0; p++) {
        char *e = strchr(p, '\n'), *q = strstr(p, m);
        is = e && q && q < e && !k_isdigit((uint8_t)q[strlen(m)]);          /* whatever a changed one says behind it */
    }
    kmfree(d);
    return is;
}

struct wprog { const struct own_file *f; int all, must, soft, seen, old[16], nold; uint64_t t; };

/* The updater's service becomes the new file in place (exec: it keeps its pid), so no new pid ever shows.  Its pid once set g went in and it did that,
 * *up: it said that it is ready since.  0: it has not (yet), or none runs */
#define OWN_UPDATER "/usr/bin/dv-software"
static int updater_new(int g, int *up)
{
    void *d = 0;
    size_t n = 0;
    char m[64], *from = 0;
    int pid = 0;
    *up = 0;
    if (vfs_read_all("/proc/kmsg", &d, &n, 1u << 20) || !d) return 0;
    ksnprintf(m, sizeof m, "own: set %d goes in", g);
    for (char *q = d; (q = strstr(q, m)) != 0; q++) from = q;
    for (char *q = from, *e; q && (q = strstr(q, "the daemon (pid ")) != 0; q = e) {
        q += 16;
        e = strchr(q, '\n');
        char *b = strstr(q, ") becomes the new one");
        if (b && (!e || b < e)) { pid = (int)kstrtol(q, 0, 10); from = q; }
        if (!e) break;
    }
    if (pid) {
        ksnprintf(m, sizeof m, "dv-software pid %d)", pid);
        *up = strstr(from, m) != 0;
    }
    kmfree(d);
    return pid;
}

/* a program that ends at once is never seen running: the session (dv-session, sessrelay.c) and svc.c say in the log that it ended */
static int prog_broke(const struct own_set *s, const struct wprog *w, int nw, char *why, size_t cap)
{
    void *d = 0;
    size_t n = 0;
    char m[64], a[2][96];
    int broke = 0;
    if (vfs_read_all("/proc/kmsg", &d, &n, 1u << 20) || !d) return 0;
    ksnprintf(m, sizeof m, "own: set %d goes in", s->id);
    char *from = 0;
    for (char *q = d; (q = strstr(q, m)) != 0; q++) from = q;
    for (int i = 0; from && i < nw && !broke; i++) {
        const char *nm = strrchr(w[i].f->path, '/') + 1;
        if (!w[i].must) continue;
        if (app_of(w[i].f->path)) {
            ksnprintf(a[0], sizeof a[0], "app: crash %s status ", app_id);
            for (char *p = from; !broke && (p = strstr(p, a[0])) != 0; ) {      /* 143, 137: somebody ended it, as start_anew() does with the old compositor */
                int st = (int)kstrtol(p += strlen(a[0]), 0, 10);
                broke = st != 143 && st != 137;
            }
            ksnprintf(a[0], sizeof a[0], "app: %s pid ", app_id);
            ksnprintf(a[1], sizeof a[1], "app: exit %s pid ", app_id);
        } else {
            ksnprintf(a[0], sizeof a[0], ": %s (pid ", nm);
            a[1][0] = 0;
        }
        for (int k = 0; k < 2 && a[k][0] && w[i].all; k++) for (char *p = from; !broke && (p = strstr(p, a[k])) != 0; ) {
            p += strlen(a[k]);
            int pid = (int)kstrtol(p, 0, 10), old = 0;
            char *e = strchr(p, '\n'), *x = strstr(p, " ended");
            for (int q = 0; q < w[i].nold; q++) old |= w[i].old[q] == pid;
            broke = !old && (k || (x && e && x < e));
        }
        if (broke) ksnprintf(why, cap, "%s ended by itself", w[i].f->path);
    }
    kmfree(d);
    return broke;
}

int own_watch(int g)
{
    struct own *o = kzalloc(sizeof *o), *c2 = kzalloc(sizeof *o);
    struct wprog *w = kcalloc(OWN_MAXFILE, sizeof *w);
    char why[200] = "", x[160];
    int nw = 0, at, rc;
    if (!o || !c2 || !w || own_read(o, why, sizeof why)) return 1;
    struct own_set *s = own_set_of(o, g);
    if (!s || o->trial != g) return 0;
    int core = core_new(s, own_set_of(o, o->now), &at) != 0 && !has_patch(g);
    for (int i = 0; i < s->nfile; i++) {
        struct own_file *f = &s->file[i];
        if (f->kind != OWN_PROGRAM || (f->flags & OWN_F_WINDOW) || !strcmp(f->path, OWN_KEEPER)) continue;
        struct own_file *was = in_set(own_set_of(o, o->now), f->path, 0);
        if (!core && !strcmp(was ? was->sha : f->orig, f->sha)) continue;    /* it is there already and goes on running */
        w[nw].f = f;
        w[nw].all = always(f->path);
        w[nw].nold = core ? 0 : pids_of(f->path, w[nw].old, 16);
        w[nw].must = w[nw].nold > 0 && (w[nw].all || app_of(f->path));     /* it ran: the new one has to come */
        nw++;
    }
    /* the desktop starts anew with this set: the windows of the other programs close with it, which is no fault of theirs.  A crash still is */
    for (int i = 0; i < nw; i++) if (!strcmp(w[i].f->path, "/usr/bin/dv-compositor")) for (int k = 0; k < nw; k++) w[k].soft = !w[k].all;
    dv_write(1, "r", 1);
    dv_syscall(33, 0, 1, 0, 0, 0, 0);                        /* watch_start goes on */
    /* until own_put is through (it has the lock), or has ended without a word */
    if (!core) {
        while ((rc = req(DVU_LOCK, 0, 0, 0, 0, 0, 0)) == -EBUSY) dv_sleep_ms(100);
        if (rc >= 0) req(DVU_UNLOCK, 0, 0, 0, 0, 0, 0);
        if (own_read(c2, x, sizeof x) || c2->trial != g) return 0;
        for (int i = 0; i < s->nfile; i++) {
            char h[65];
            if (s->file[i].kind == OWN_CORE || (s->file[i].flags & OWN_F_WINDOW)) continue;
            if (sha_of(s->file[i].path, h) || strcmp(h, s->file[i].sha)) { ksnprintf(why, sizeof why, "it did not go in completely"); goto back; }
        }
    }
    uint64_t t0 = clock_ms(), asked = core ? t0 : 0, desk = core ? 0 : t0, last = 0;
    for (;;) {
        uint64_t now = clock_ms();
        int all_up = 1;
        for (int i = 0; i < nw; i++) {
            int pid[32], n = pids_of(w[i].f->path, pid, 32), fresh = 0;
            for (int k = 0; k < n; k++) {
                int old = 0;
                for (int q = 0; q < w[i].nold; q++) old |= w[i].old[q] == pid[k];
                if (!old && (!fresh || pid[k] == w[i].seen)) fresh = pid[k];
            }
            if (!w[i].must && !(core && w[i].all)) continue;
            if (!core && !strcmp(w[i].f->path, OWN_UPDATER)) {
                int up, dm = updater_new(g, &up), there = 0, before = 0;
                for (int k = 0; k < n; k++) { there |= pid[k] == dm; for (int q = 0; q < w[i].nold; q++) before |= w[i].old[q] == pid[k]; }
                if (dm && !there && !asked) { ksnprintf(why, sizeof why, "%s ended by itself", w[i].f->path); goto back; }
                if (dm && !w[i].seen && up) { w[i].seen = dm; w[i].t = now; SAY("watch: %s runs (pid %d, the service)", w[i].f->path, dm); }
                if (dm) {                                        /* its window is only one more of it */
                    if (!w[i].seen || now - w[i].t < 3000) all_up = 0;
                    if (!asked && !w[i].seen && now - t0 > OWN_UP_MS) { ksnprintf(why, sizeof why, "%s did not start", w[i].f->path); goto back; }
                    continue;
                }
                if (before && !asked) { if (now - t0 < 15000) all_up = 0; continue; }       /* it has not looked yet, or waits for a restart: the old one is no fault */
            }
            if (w[i].soft) continue;
            if (fresh && !w[i].seen) { w[i].seen = fresh; w[i].t = now; SAY("watch: %s runs (pid %d)", w[i].f->path, fresh); }
            else if (w[i].seen && fresh != w[i].seen && (w[i].all || !asked)) { ksnprintf(why, sizeof why, "%s ended by itself", w[i].f->path); goto back; }
            if (!w[i].seen || now - w[i].t < 3000) all_up = 0;
            else if (!asked && !drew(w[i].f->path, w[i].seen)) {
                all_up = 0;
                if (now - w[i].t > 12000) { ksnprintf(why, sizeof why, "%s does not draw anything", w[i].f->path); goto back; }      /* before kdisp.c sends for Recovery */
            }
            if (!asked && !w[i].seen && now - t0 > OWN_UP_MS) { ksnprintf(why, sizeof why, "%s did not start", w[i].f->path); goto back; }
        }
        if (now - last > (asked ? 1000 : 400)) {
            last = now;
            if (addon_broke(s, why, sizeof why) || (!asked && prog_broke(s, w, nw, why, sizeof why))) goto back;
            if (!own_read(c2, x, sizeof x) && (c2->trial != g || over(c2))) return 0;      /* kept, or taken back by somebody else */
            if (!desk) {
                void *d = 0;
                size_t n = 0;
                if (!vfs_read_all("/proc/kmsg", &d, &n, 1u << 20) && d && strstr(d, "wm: desktop up")) desk = now;
                kmfree(d);
            }
        }
        if (!asked && all_up && now - t0 > 3000) {
            if (lock(x, sizeof x)) goto next;
            if (!own_read(o, x, sizeof x) && o->trial == g) {
                for (int i = 0; i < s->nwith; i++) { struct own_change *c = own_change_of(o, s->with[i]); if (c && c->state == OWN_TRIED) own_state_go(c, OWN_ASKING); }
                if (!own_write(o, x, sizeof x)) asked = now;
            }
            unlock();
            SAY("set %d runs: the owner is asked", g);
        }
        if (asked && desk && now - (core ? desk : asked) > (core ? OWN_KEEP_CORE_MS : OWN_KEEP_MS)) { strlcpy(why, "nobody said Keep", sizeof why); goto back; }
        if (core && !desk && now - t0 > 300000) return 0;    /* trywd.c gives up a core without a desktop */
    next:
        dv_sleep_ms(200);
    }
back:
    SAY("set %d is given up: %s", g, why);
    if (lock(x, sizeof x)) dv_sleep_ms(5000);
    if (own_read(o, x, sizeof x) || o->trial != g) { unlock(); return 0; }
    rc = own_back(o, o->now, OWN_GIVEN_UP, 0, x, sizeof x);
    unlock();
    tell("Your change was taken back", rc == 1 ? "DeviOS's kernel from before comes back with the next restart." : "What was there before runs again.");
    return rc < 0;
}

/* ------------------------------------------------------------ an update of DeviOS was here */
/* what the update kept as "the version before" of a part is DeviOS's original, not the owner's own: going back puts DeviOS back */
static struct own *up_o;
static void prev_right(const char *dir, const char *name)
{
    for (int i = 0; i < up_o->nset; i++) for (int j = 0; j < up_o->set[i].nfile; j++) {
        struct own_file *f = &up_o->set[i].file[j];
        char p[400], from[120], h[65];
        struct vfs_stat st;
        if (f->kind == OWN_CORE) continue;
        ksnprintf(p, sizeof p, "%s/%s/files%s", dir, name, f->path);
        if (vfs_stat(p, &st) || sha_of(p, h) || strcmp(h, f->sha)) continue;
        ksnprintf(from, sizeof from, OWN_ORIG "/%s", f->orig);
        int rc = f->orig[0] ? put(p, from, f->orig, f->kind) : dv_unlink(p);
        SAY("the version before of %s is DeviOS's own: %s", f->path, rc ? kstrerror(rc) : "done");
    }
}

int own_updated(own_prog p, char *why, size_t cap)
{
    struct own *o = kzalloc(sizeof *o);
    int rc = o ? own_read(o, why, cap) : -ENOMEM, n = 0, behind = 0, tried = 0, older = 0, at = 0, core = 0;
    if (rc || (!o->now && !o->trial)) { kmfree(o); return rc; }
    if ((rc = lock(why, cap))) { kmfree(o); return rc; }
    up_o = o;
    names("/var/lib/dvpkg/previous", prev_right);
    for (int k = 0; k < o->nset; k++) {
        struct own_set *x = &o->set[k];
        int on = x->id == o->trial;
        for (int i = 0; i < x->nfile; i++) {
            struct own_file *f = &x->file[i];
            char h[65] = "";
            const char *path = f->kind == OWN_CORE ? "/boot/kernel.bin" : f->path;
            int in = own_listed_sha ? own_listed_sha(path, h) : -1;
            if (in < 0 || !(in ? strcmp(h, f->orig) != 0 : f->orig[0] != 0)) continue;
            /* there was none here when the set went in (a program of DeviOS that is not installed): newer only when DeviOS's own lies there now */
            if (in && !f->orig[0]) { char is[65] = ""; if (sha_of(path, is) || strcmp(is, h)) continue; }
            if (on) tried++;
            else if (x->id == o->now) behind++;
            else if (x->id == o->before) { o->before = 0; older = 1; }       /* nothing to go back to: half of it would be left out */
            else continue;
            SAY("%s: DeviOS has a newer one", path);
        }
    }
    if (o->trial && (behind || tried)) own_back(o, o->now, OWN_GIVEN_UP, p, why, cap);
    struct own_set *s = own_set_of(o, o->now);
    if (behind) {
        for (int i = 0; i < s->nwith; i++) { struct own_change *c = own_change_of(o, s->with[i]); if (c && !own_state_go(c, OWN_BEHIND)) n++; }
        core = core_file(s, &at) != 0;
        o->before = 0;
        o->trial = o->now;                                   /* all of it goes: the parts belong together */
        o->now = 0;
        if ((rc = own_write(o, why, cap)) == 0) rc = go_to(o, 0, 1, p, why, cap);
        if (!rc && core && !(rc = core_to_slot(0, "", why, cap))) own_restart = 1;
        if (!rc) {
            o->trial = 0;
            tidy(o);
            if (!(rc = own_write(o, why, cap))) sweep(o);
        }
        SAY("an update of DeviOS: %d change%s wait%s to be brought over%s%s", n, n == 1 ? "" : "s", n == 1 ? "s" : "", rc ? ": " : "", rc ? why : "");
    } else if (older && !o->trial) {
        tidy(o);
        if (!(rc = own_write(o, why, cap))) sweep(o);
    }
    if (!behind && !rc && o->now && !o->trial) rc = go_to(o, o->now, 0, p, why, cap);        /* nothing newer for them: they stay */
    unlock();
    kmfree(o);
    return rc < 0 ? rc : n;
}

int own_is(const char *path, const char *sha)
{
    struct own *o = kzalloc(sizeof *o);
    char why[160];
    int is = 0;
    if (o && !own_read(o, why, sizeof why)) {
        for (int i = 0; i < o->nset && !is; i++) {
            struct own_file *f = o->set[i].id == o->now || o->set[i].id == o->trial ? in_set(&o->set[i], path, 0) : 0;
            is = f && !strcmp(f->sha, sha);
        }
    }
    kmfree(o);
    return is;
}
