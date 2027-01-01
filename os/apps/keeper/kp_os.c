/* kp_os.c -- changes of DeviOS itself (kp_int.h; the words: own.h; the way of a change: keeper.h, CHANGING DeviOS; the kit's commands: kit_os.h).
 *
 * An offer: the window names a build and says something about it.  What it really touches the keeper finds out here, from the kit's record of that
 * build: which files take the place of which (the path says what kind each is), which sources are different, whether one of those that protect the owner
 * is among them.  The bytes are copied into OWN_SETS/G before the card is drawn, their SHA-256 is made from the copies, and exactly those go in
 * after the click: what lies in the project meanwhile counts for nothing.  The window's words stand on the card as its words.
 *
 * Afterwards own.c does it, in a process of its own; dv-recovery waits beside it and takes everything back when nobody says Keep.  Here the question is
 * asked, and what the record says is passed on to the window. */
#include "kp_int.h"

int file_sha(const char *path, uint64_t max, uint8_t out[32]);                /* apps/actions */
#ifndef ESTALE
#define ESTALE 116
#endif
#define SRC PROJECTS "/" KP_DEVIOS
#define MOST 24                                              /* parts that stand one by one on a card; more: how many */

int os_there(void)
{
    struct vfs_stat st;
    return !vfs_stat(DEVIOS_TAR, &st) || !vfs_stat(SRC "/.kit/tar", &st);
}
static int is_on(const char *path)                           /* "1": nothing else, no file, one that cannot be read: off */
{
    char *d = 0;
    size_t n = 0;
    int r = vfs_read_all(path, (void **)&d, &n, 100), on = !r && d && n >= 1 && d[0] == '1' && (n == 1 || (n == 2 && d[1] == '\n'));
    kmfree(d);
    return on;
}
int os_full(void) { return !kp_chat && is_on(OWN_FULL); }                     /* the Help chat always asks */
int os_protects(void) { return is_on(OWN_PROTECT) || os_full(); }
int os_unfenced(void) { return !kp_chat && is_on(OWN_UNFENCED); }             /* the Help chat never leaves the fence */

/* ------------------------------------------------------------ names in DeviOS's source */
int os_file(const char *t, const char **why)
{
    char p[300], real[1024];
    size_t n = strlen(t);
    struct vfs_stat st;
    *why = "Names in DeviOS's source have their folders, like user/shell/sh_taskbar.c. search_source finds them.";
    if (!n || n > 159 || t[0] == '/' || t[0] == '.' || t[0] == '-' || t[n - 1] == '/') return 0;
    for (size_t i = 0; i < n; i++) if (!k_isalnum((uint8_t)t[i]) && !strchr("._-/+", t[i])) return 0;
    if (strstr(t, "//") || strstr(t, "/.") || strstr(t, "..")) return 0;       /* also .kit, .changes, .builds: those are the kit's */
    ksnprintf(p, sizeof p, SRC "/%s", t);
    *why = "That name is a folder or a link, not a file.";
    if (!vfs_lstat(p, &st) && (!S_ISREG(st.mode) || path_real(p, real, sizeof real) || strcmp(p, real))) return 0;
    *why = 0;
    return 1;
}

static const char NO_PROTECT[] = "This is one of the parts that protect you and this computer. DeviBuilder may only change them when you have allowed it: Settings, DeviBuilder.";
static void trial_begin(int g, int restart, int window);
static struct sb last;                                       /* "PATH same|new|failed" of the last build, for W_PARTS */
static int building;

static int src_job(struct req *r, const char *a, const char *b, const char *c, const char *d, const char *e, int ms, void (*fin)(struct req *r, int rc))
{
    char *av[] = { (char *)KIT, (char *)KIT_OS, (char *)a, (char *)b, (char *)c, (char *)d, (char *)e, 0 };
    return req_job(r, av, ms, fin);
}
static const char *why_of(const struct sb *o) { const char *w = kit_why(o); return *w ? w : "It did not work."; }
static void plain_end(struct req *r, int rc)                 /* the kit's words are the answer */
{
    (void)rc;
    int ok = kit_ok(&r->out);
    const char *w = ok ? "" : why_of(&r->out);
    req_end(r, ok ? 0 : !strncmp(w, "protected:", 10) ? -EPERM : -EIO, 0, !strncmp(w, "protected: ", 11) ? NO_PROTECT : w);
}

/* ------------------------------------------------------------ opening, writing, naming, searching */
static void open_line(struct job *j, char *l)
{
    struct req *r = j->arg;
    if (!strncmp(l, "unpack ", 7)) { char t[100]; ksnprintf(t, sizeof t, "progress %ld DeviOS's source is unpacked", KCLAMP(kstrtol(l + 7, 0, 10), 0l, 100l)); req_line(r, t); }
    else if (r->out.n < (1 << 20)) sb_fmt(&r->out, "%s\n", l);
}
static int behind;                                           /* DeviOS has a newer source than the project */
static void open_end(struct req *r, int rc)
{
    struct sb o = { 0 };
    if (!kit_ok(&r->out)) { plain_end(r, rc); return; }
    behind = kit_num(&r->out, "behind=") == 1;
    for (const char *l = r->out.p, *e; l && *l; l = e ? e + 1 : 0) {
        e = strchr(l, '\n');
        if (!strncmp(l, "file ", 5)) sb_fmt(&o, "%.*s\n", e ? (int)(e - l) : (int)strlen(l), l);
    }
    req_text(r, o.p, o.n);
    sb_free(&o);
    req_end(r, 0, (uint32_t)behind, "");
}
int os_open(struct req *r) { r->j.line = open_line; return src_job(r, "open", 0, 0, 0, 0, 900000, open_end); }

static int put_no;
static void write_end(struct req *r, int rc) { dv_unlink(r->s); plain_end(r, rc); }
int os_write(struct req *r, const char *name, const char *text, uint32_t n)
{
    const char *why;
    uint32_t o = 0;
    if (!os_file(name, &why)) { req_end(r, -EINVAL, 0, why); return 0; }
    if (own_protected_source(name) && !os_protects()) { req_end(r, -EPERM, 0, NO_PROTECT); return 0; }
    if (building) { req_end(r, -EBUSY, 0, "DeviOS's parts are being built: wait until that is done, then write."); return 0; }
    ksnprintf(r->s, sizeof r->s, KP_DIR "/put-%d", ++put_no % 32);
    dv_unlink(r->s);
    int fd = dv_open(r->s, DV_O_WRONLY | DV_O_CREAT | DV_O_TRUNC | DV_O_CLOEXEC | O_NOFOLLOW, 0600);
    while (fd >= 0 && o < n) { long w = dv_write(fd, text + o, n - o); if (w == -EINTR) continue; if (w <= 0) break; o += (uint32_t)w; }
    if (fd >= 0) dv_close(fd);
    if (o < n) { req_end(r, -ENOSPC, 0, "The file could not be written."); return 0; }
    strlcpy(r->proj, KP_DEVIOS, sizeof r->proj);
    char f[200];
    strlcpy(f, name, sizeof f);
    return src_job(r, "write", f, r->s, 0, 0, 60000, write_end);
}

static void change_end(struct req *r, int rc)
{
    char t[16];
    int n = kit_num(&r->out, "change=");
    if (!kit_ok(&r->out) || n < 1) { plain_end(r, rc); return; }
    req_text(r, t, ksnprintf(t, sizeof t, "%d", n));
    req_end(r, 0, (uint32_t)n, "");
}
static size_t strspn_digits(const char *s) { size_t n = 0; while (k_isdigit((uint8_t)s[n])) n++; return n; }
static void search_end(struct req *r, int rc)
{
    struct sb o = { 0 };
    if (!kit_ok(&r->out)) { plain_end(r, rc); return; }
    for (const char *l = r->out.p, *e; l && *l; l = e ? e + 1 : 0) {
        e = strchr(l, '\n');
        if (strncmp(l, "result ", 7)) sb_fmt(&o, "%.*s\n", e ? (int)(e - l) : (int)strlen(l), l);
    }
    req_text(r, o.p, o.n);
    sb_free(&o);
    req_end(r, 0, 0, "");
}

/* ------------------------------------------------------------ the parts: what the kit says of them, and what the keeper makes of it */
/* The path says what it is.  Nobody's word can make a program of an add-on */
static int kind_of(const char *path)
{
    size_t n = strlen(path);
    if (!strcmp(path, OWN_CORE_PATH)) return OWN_CORE;
    if (strstr(path, "/.") || strstr(path, "//") || !plain_text(path, (int)n, 0) || strchr(path, ' ')) return 0;
    if (!strncmp(path, "/boot/", 6) || path[0] != '/') return OWN_BOOT;
    if (!strncmp(path, "/lib/modules/", 13) || (n > 3 && !strcmp(path + n - 3, ".ko"))) return !strncmp(path, "/lib/modules/", 13) && n > 3 && !strcmp(path + n - 3, ".ko") ? OWN_ADDON : 0;
    return !strncmp(path, "/usr/", 5) || !strncmp(path, "/bin/", 5) || !strncmp(path, "/sbin/", 6) ? OWN_PROGRAM : 0;
}
static int flags_of(const char *path, int kind, int said)
{
    if (own_protected_part(path)) said |= OWN_F_PROTECTS;
    if (!strcmp(path, KP_ORIGINAL)) said |= OWN_F_WINDOW; else said &= ~OWN_F_WINDOW;
    if (kind == OWN_ADDON && own_disk_source(path)) said |= OWN_F_DISK;
    if (kind == OWN_CORE || kind == OWN_BOOT) said |= OWN_F_RESTART;
    return said;
}
static int state_of(const char *path)
{
    size_t n = strlen(path);
    for (const char *l = last.p; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : 0)
        if (!strncmp(l, path, n) && l[n] == ' ') return !strncmp(l + n + 1, "same", 4) ? KB_SAME : !strncmp(l + n + 1, "new", 3) ? KB_NEW : KB_FAILED;
    return KB_NOT;
}
static void parts_end(struct req *r, int rc)                 /* part PATH KIND flags=N WORDS */
{
    struct kp_w w = { 0 }, b = { 0 };
    uint32_t n = 0;
    if (!kit_ok(&r->out)) { plain_end(r, rc); return; }
    for (char *l = r->out.p, *e; l && *l; l = e ? e + 1 : 0) {
        if ((e = strchr(l, '\n'))) *e = 0;
        char *path = l + 5, *k = strncmp(l, "part ", 5) ? 0 : strchr(path, ' '), *f = k ? strstr(k, " flags=") : 0, *t = f ? strchr(f + 7, ' ') : 0;
        if (!f || n == 300) continue;
        *k = 0;
        int kind = kind_of(path), fl = (int)kstrtol(f + 7, 0, 10);
        if (!kind) continue;
        kp_t(&b, path, -1);
        kp_t(&b, t && plain_text(t + 1, (int)strlen(t + 1), 0) ? t + 1 : path, -1);
        kp_u(&b, (uint32_t)kind); kp_u(&b, (uint32_t)flags_of(path, kind, fl)); kp_u(&b, (uint32_t)state_of(path));
        n++;
    }
    kp_u(&w, n);
    if (w.p && b.p) { char *m = krealloc(w.p, w.n + b.n); if (m) { memcpy(m + w.n, b.p, b.n); w.p = m; w.n += b.n; w.cap = w.n; } else w.bad = 1; }
    kmfree(b.p);
    if (r->id) kp_send(&K, K_PARTS, r->id, &w); else kmfree(w.p);
    req_end(r, 0, n, "");
}

/* ------------------------------------------------------------ building, trying, looking */
static void osb_line(struct job *j, char *l)
{
    struct req *r = j->arg;
    req_line(r, l);
    if (!strncmp(l, "part ", 5) && last.n < 60000) sb_fmt(&last, "%s\n", l + 5);
    if (!strncmp(l, "result ", 7) || !strncmp(l, "note ", 5)) sb_fmt(&r->out, "%s\n", l);
}
static void osb_end(struct req *r, int rc)
{
    int ok = kit_ok(&r->out), n = kit_num(&r->out, "build=");
    (void)rc;
    building = 0;
    if (!strstr(r->out.p ? r->out.p : "", "result ")) req_line(r, r->j.killed ? "result failed it was stopped" : "result failed it did not say why");
    req_end(r, ok ? 0 : -EIO, n > 0 ? (uint32_t)n : 0, ok ? "" : why_of(&r->out));
}
/* one after the other: every part of the last build that is no program */
static void try_next(struct req *r, int rc);
static void try_line(struct job *j, char *l) { struct req *r = j->arg; if (!strncmp(l, "try ", 4)) req_line(r, l); if (!strncmp(l, "try ", 4) || !strncmp(l, "result ", 7)) sb_fmt(&r->out, "%s\n", l); }
static void try_next(struct req *r, int rc)
{
    char path[200];
    int i = 0;
    (void)rc;
    if (r->n && !kit_ok(&r->out)) { r->act = -2; if (!strstr(r->out.p ? r->out.p : "", "try ")) { char t[400]; ksnprintf(t, sizeof t, "try %s no %s", r->s, why_of(&r->out)); req_line(r, t); } }
    sb_free(&r->out);
    for (const char *l = last.p; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : 0) {
        const char *z = strchr(l, ' ');
        if (!z || z - l >= (long)sizeof path || strncmp(z + 1, "new", 3)) continue;
        strlcpy(path, l, (size_t)(z - l) + 1);
        int k = kind_of(path);
        if ((k != OWN_ADDON && k != OWN_CORE) || i++ < r->n) continue;
        r->n++;
        strlcpy(r->s, path, sizeof r->s);
        r->j.line = try_line;
        src_job(r, "try", r->s, 0, 0, 0, 600000, try_next);
        return;
    }
    req_end(r, r->act == -2 ? -EIO : 0, (uint32_t)r->n, r->act == -2 ? "Not everything of it fits the running DeviOS." : "");
}

static void osl_end(struct req *r, int rc)
{
    (void)rc;
    if (!r->out.n) req_line(r, r->j.killed ? "result failed it took too long" : "result failed it did not say why");
    int ok = kit_ok(&r->out);
    req_end(r, ok ? 0 : -EIO, 0, "");
}

int os_kit(struct req *r, int op, const char *word, char **step, int n)
{
    char *av[64] = { (char *)KIT, (char *)KIT_OS };
    int k = 2;
    if (op == KK_BUILD) {
        if (building) { req_end(r, -EBUSY, 0, "DeviOS is being built already, for this session or another one: one build at a time. Wait for its end, then build again."); return 1; }
        sb_free(&last);
        building = 1;
        r->j.line = osb_line;
        if (src_job(r, "build", 0, 0, 0, 0, 3600000, osb_end)) building = 0;
    } else if (op == KK_TRY) {
        r->n = r->act = 0;
        try_next(r, 0);
    } else if (op == KK_LOOK) {
        if (kind_of(word) != OWN_PROGRAM) { req_end(r, -EINVAL, 0, "Only a program with a window can be looked at."); return 1; }
        av[k++] = (char *)"look"; av[k++] = r->s;
        for (int i = 0; i < n && k < 60; i++) { av[k++] = (char *)"--step"; av[k++] = step[i]; }
        av[k] = 0;
        r->n = 0;
        r->j.line = look_line;
        req_job(r, av, 300000, osl_end);                     /* what is not built yet is built first */
    } else return 0;
    return 1;
}

/* ------------------------------------------------------------ an offer: what is in it */
static struct offer {
    struct req *r;                                           /* who asked; 0: nothing is on offer */
    struct own *o;                                           /* the record as it was, with the changes of this one */
    struct own_set s;
    int build, live, taking, back, strong, twice, boot;      /* live: both patches are there; taking: the change that is taken back; back: to this set, no new one (-1: there is one) */
    char words[OWN_MAXFILE][100];
    struct sb sources, what, exact, says;
    char title[160], names[300], window[256];
    int same[OWN_MAXFILE], has_window, nparts, kern, core;   /* same: this file runs already, kept earlier; nparts, kern, core: what becomes another one */
    int keeper_out;                                          /* the build has a changed keeper, the set has the kernel: the keeper stays DeviOS's (own_keeper_stays) */
} F;
static struct job pj;                                        /* own.c at work, in a copy of this process */
static struct sb pout;
static struct { struct req *r; struct sb list; int model, restart; char names[200]; } U;     /* "Undo all DeviBuilder changes to DeviOS": who asked, what goes */
#define UNDO_TITLE "Undo all DeviBuilder changes to DeviOS"

static void offer_free(int keep)
{
    char p[100], f[140];
    if (!keep && F.s.id > 0) {                               /* the copies that nobody wants */
        ksnprintf(p, sizeof p, OWN_SETS "/%d", F.s.id);
        for (int i = 1; i <= F.s.nfile; i++) { ksnprintf(f, sizeof f, "%s/%d", p, i); dv_unlink(f); }
        ksnprintf(f, sizeof f, "%s/to.dvlp", p); dv_unlink(f);
        ksnprintf(f, sizeof f, "%s/back.dvlp", p); dv_unlink(f);
        dv_syscall(84, (long)p, 0, 0, 0, 0, 0);
    }
    kmfree(F.o);
    sb_free(&F.sources); sb_free(&F.what); sb_free(&F.exact); sb_free(&F.says);
    memset(&F, 0, sizeof F);
}
static void offer_no(int rc, const char *why)
{
    struct req *r = F.r;
    klog(KLOG_INFO, TAG ": an offer is not shown: %s", why);
    offer_free(0);
    if (r) req_end(r, rc, 0, why);
}

static int sha_text(const char *path, char o[65])
{
    uint8_t h[32];
    int r = file_sha(path, 256u << 20, h);
    o[0] = 0;
    for (int i = 0; !r && i < 32; i++) ksnprintf(o + 2 * i, 3, "%02x", h[i]);
    return r;
}
static int copy_in(const char *from, const char *to)         /* a built file, from the project's folder into ours; no link, nothing that leads elsewhere */
{
    static const char below[] = SRC "/.builds/";
    char real[1024], *d = 0;
    size_t n = 0, o = 0;
    struct vfs_stat st;
    if (strncmp(from, below, sizeof below - 1) || path_real(from, real, sizeof real) || strcmp(from, real) || vfs_lstat(from, &st) || !S_ISREG(st.mode)) return -EINVAL;
    int r = vfs_read_all(from, (void **)&d, &n, 64u << 20);
    if (r || !n) { kmfree(d); return r ? r : -EINVAL; }
    int fd = dv_open(to, DV_O_WRONLY | DV_O_CREAT | DV_O_TRUNC | DV_O_CLOEXEC | O_NOFOLLOW, 0600);
    while (fd >= 0 && o < n) { long w = dv_write(fd, d + o, n - o); if (w == -EINTR) continue; if (w <= 0) break; o += (size_t)w; }
    if (fd >= 0) dv_close(fd);
    kmfree(d);
    return fd < 0 ? fd : o < n ? -ENOSPC : 0;
}

/* DeviOS's original of what lies there now: that file, or the original the record names for an own one */
static int orig_of(struct own_file *f)
{
    const char *path = f->kind == OWN_CORE ? "/boot/kernel.bin" : f->path;
    struct own_set *now = own_set_of(F.o, F.o->now);
    struct vfs_stat st;
    for (int i = 0; now && i < now->nfile; i++) if (!strcmp(now->file[i].path, f->path)) { strlcpy(f->orig, now->file[i].orig, sizeof f->orig); return 0; }
    f->orig[0] = 0;
    if (vfs_stat(path, &st)) return 0;                       /* DeviOS has no such file */
    return sha_text(path, f->orig);
}

static const struct own_file *runs_now(const char *path)      /* what the kept changes have there */
{
    const struct own_set *n = own_set_of(F.o, F.o->now);
    for (int i = 0; n && i < n->nfile; i++) if (!strcmp(n->file[i].path, path)) return &n->file[i];
    return 0;
}

static const char *next_word(char **p) { char *w = *p; while (*w == ' ') w++; char *e = strchr(w, ' '); if (e) { *e = 0; *p = e + 1; } else *p = w + strlen(w); return w; }

/* one built file into the offer: its copy in sets/G, its SHA, DeviOS's original.  0, or why not */
static const char *file_in(int kind, int fl, const char *path, const char *from, const char *dir, int *kernel)
{
    char p2[200];
    if (F.s.nfile == OWN_MAXFILE) return "There are too many parts in it.";
    struct own_file *f = &F.s.file[F.s.nfile];
    f->kind = kind_of(path);
    if (f->kind == OWN_BOOT || kind == OWN_BOOT) { F.boot = 1; return 0; }
    if (!f->kind || strlen(path) >= sizeof f->path) return "One of its parts would go to a place where no part of DeviOS lies.";
    if (kind != f->kind) klog(KLOG_WARN, TAG ": the build calls %s a thing of kind %d, it is of kind %d", path, kind, f->kind);
    strlcpy(f->path, path, sizeof f->path);
    f->flags = flags_of(path, f->kind, fl & (OWN_F_PROTECTS | OWN_F_DISK | OWN_F_RESTART | OWN_F_ABI));
    *kernel |= f->kind != OWN_PROGRAM;
    F.s.nfile++;
    ksnprintf(p2, sizeof p2, "%s/%d", dir, F.s.nfile);
    if (copy_in(from, p2) || sha_text(p2, f->sha)) return "A built file is not where it should be. Build it again.";
    if (orig_of(f)) return "DeviOS's own file could not be read.";
    const struct own_file *is = runs_now(f->path);
    F.same[F.s.nfile - 1] = is && !strcmp(is->sha, f->sha);
    if (f->flags & OWN_F_WINDOW) { F.has_window = 1; if (!F.same[F.s.nfile - 1]) strlcpy(F.window, p2, sizeof F.window); }
    return 0;
}

/* The kit's record of the build, line by line.  0, or why it cannot be offered */
static const char *offer_read(char *t)
{
    char *e, p[200], p2[200];
    int g = 0, new_protect = 0, disk = 0, kernel = 0, kp_kind = 0, kp_fl = 0;
    char *to = 0, *back = 0, *kp_from = 0;
    const char *why;
    if (own_read(F.o, p, sizeof p)) return "The record of your own changes is damaged. In Recovery, \"Start without my own changes\" puts DeviOS back; the changes' source stays.";
    if (F.o->trial) return "Another change is being tried now. Say first whether it should stay.";
    for (int i = 0; i < F.o->nset; i++) g = KMAX(g, F.o->set[i].id);
    vfs_mkdir_p(OWN_SETS, 0700);
    dv_syscall(90, (long)OWN_DIR, 0700, 0, 0, 0, 0);
    { struct vfs_dirent de; int err = 0; vfs_file *d = vfs_open(OWN_SETS, 0200000, 0, &err); while (d && vfs_readdir(d, &de) > 0) g = KMAX(g, (int)kstrtol(de.name, 0, 10)); if (d) vfs_close(d); }
    F.s.id = g + 1;
    ksnprintf(p, sizeof p, OWN_SETS "/%d", F.s.id);
    vfs_mkdir_p(p, 0700);
    for (char *l = t; l && *l; l = e ? e + 1 : 0) {
        if ((e = strchr(l, '\n'))) *e = 0;
        char *a = l;
        const char *k = next_word(&a);
        if (!strcmp(k, "base")) strlcpy(F.s.base, next_word(&a), sizeof F.s.base);
        else if (!strcmp(k, "with")) { int n = (int)kstrtol(a, 0, 10); if (n > 0 && F.s.nwith < OWN_MAXCHANGE) F.s.with[F.s.nwith++] = n; }
        else if (!strcmp(k, "source")) {
            if (own_protected_source(a)) new_protect = 1;
            if (own_disk_source(a)) disk = 1;
            if (plain_text(a, (int)strlen(a), 0)) sb_fmt(&F.sources, "%s\n", a);
        } else if (!strcmp(k, "object")) { const char *z = strrchr(a, ' '); if (!z || strcmp(z + 1, "same")) new_protect = 1; }
        else if (!strcmp(k, "patch")) { const char *w = next_word(&a); if (!strcmp(w, "to")) to = a; else if (!strcmp(w, "back")) back = a; }
        else if (!strcmp(k, "words")) {
            const char *w = next_word(&a);
            for (int i = 0; i < F.s.nfile; i++) if (!strcmp(F.s.file[i].path, w) && plain_text(a, (int)strlen(a), 0)) strlcpy(F.words[i], a, sizeof F.words[i]);
        } else if (!strcmp(k, "file")) {
            int kind = (int)kstrtol(next_word(&a), 0, 10), fl = (int)kstrtol(next_word(&a), 0, 10);
            const char *path = next_word(&a);
            if (!strcmp(path, OWN_KEEPER)) { kp_kind = kind; kp_fl = fl; kp_from = a; continue; }        /* last: whether it goes along depends on the rest */
            if ((why = file_in(kind, fl, path, a, p, &kernel))) return why;
        }
    }
    /* The keeper stays DeviOS's then, as with the switch off */
    if (kp_from && own_keeper_stays(&F.s)) F.keeper_out = 1;
    else if (kp_from && (why = file_in(kp_kind, kp_fl, OWN_KEEPER, kp_from, p, &kernel))) return why;
    if (F.boot) return "It changes the very first part that starts the computer (boot.asm or anim.asm). That is never put in from here: with a mistake in it the computer would not start at all, and nothing could bring it back by itself.";
    static char lost[1200];                                  /* the NVIDIA card's) */
    if (own_abi_lost(&F.s, lost, sizeof lost) > 0) return lost;
    for (int i = 0; i < F.s.nfile; i++) {                    /* what the sources say holds for every part of the kernel, whoever says which it is in */
        struct own_file *f = &F.s.file[i];
        if (disk && f->kind != OWN_PROGRAM) f->flags |= OWN_F_DISK;
        if (new_protect && (f->kind != OWN_PROGRAM || !kernel)) f->flags |= OWN_F_PROTECTS;
        if (f->flags & OWN_F_PROTECTS) F.strong = 2;
        if ((f->flags & OWN_F_DISK) && !F.same[i]) F.twice = 1;
    }
    if (new_protect) F.strong = 2;
    if (F.strong == 2 && !os_protects()) return NO_PROTECT;
    if (to && back) {
        ksnprintf(p2, sizeof p2, "%s/to.dvlp", p);
        F.live = !copy_in(to, p2);
        ksnprintf(p2, sizeof p2, "%s/back.dvlp", p);
        if (F.live && copy_in(back, p2)) { F.live = 0; ksnprintf(p2, sizeof p2, "%s/to.dvlp", p); dv_unlink(p2); }
    }
    return 0;
}

#define KEEPER_OUT "DeviBuilder's keeper, which shows its cards and its own window, stays as DeviOS made it, so it keeps its old look until the next release of DeviOS; everything else of the change goes in."

/* the names the owner gave their changes, for the title: "Taller taskbar" */
static void names_add(int id)
{
    const struct own_change *c = own_change_of(F.o, id);
    if (!c || strlen(F.names) > sizeof F.names - 90) return;
    ksnprintf(F.names + strlen(F.names), sizeof F.names - strlen(F.names), "%s\"%s\"", F.names[0] ? ", " : "", c->name);
}
static int in_now(int id)
{
    const struct own_set *n = own_set_of(F.o, F.o->now);
    for (int i = 0; n && i < n->nwith; i++) if (n->with[i] == id) return 1;
    return 0;
}

/* the names stand in the kit's list; the record gets what it does not have yet */
static void changes_in(char *t, int build)                   /* change N in|out|clash "NAME" files=K [open] */
{
    for (char *l = t, *e; l && *l; l = e ? e + 1 : 0) {
        if ((e = strchr(l, '\n'))) *e = 0;
        char *q = strncmp(l, "change ", 7) ? 0 : strchr(l, '"'), *z = q ? strrchr(q + 1, '"') : 0;
        int id = q ? (int)kstrtol(l + 7, 0, 10) : 0;
        if (!z || id < 1) continue;
        *z = 0;
        struct own_change *c = own_change_of(F.o, id);
        if (!c) {
            if (F.o->nchange == OWN_MAXCHANGE) continue;
            c = &F.o->change[F.o->nchange++];
            c->id = id;
            c->state = OWN_MADE;
            c->when = clock_time();
        }
        if (c->state != OWN_KEPT) c->build = build;
        char n[80];
        strlcpy(n, q + 1, sizeof n);
        strlcpy(c->name, name_plain(n, 79) ? n : "A change", sizeof c->name);
    }
}

static int devios_build(void)                                /* "number=260" */
{
    char *d = 0, t[4097] = "";
    size_t n = 0;
    if (!vfs_read_all("/etc/devios-release", (void **)&d, &n, 4096) && d) strlcpy(t, d, KMIN(n + 1, sizeof t));
    kmfree(d);
    const char *p = !strncmp(t, "number=", 7) ? t : strstr(t, "\nnumber=");
    return p ? (int)KCLAMP(kstrtol(strchr(p, '=') + 1, 0, 10), 0l, 1000000l) : 0;
}

/* The card, in plain words, from what was found: which parts, restart or not, what can go wrong.  Only what becomes another file than the one that
 * runs now: what earlier changes put in stays as it is */
static void offer_words(void)
{
    static struct { const struct own_file *f; const char *w; int back; } v[2 * OWN_MAXFILE];
    int nv = 0, np = 0, na = 0, core = 0, core_back = 0, comp = 0, shell = 0, lin = 0, abi = 0, shown = 0, stay = 0;
    struct sb *w = &F.what, *x = &F.exact;
    const struct own_set *now = own_set_of(F.o, F.o->now);
    for (int i = 0; i < F.s.nfile; i++) {
        stay += F.same[i];
        if (F.same[i]) continue;
        v[nv].f = &F.s.file[i]; v[nv].w = F.words[i]; v[nv++].back = 0;
    }
    for (int i = 0; now && i < now->nfile; i++) {            /* what goes with the change: DeviOS's own comes back */
        int in = 0;
        for (int k = 0; k < F.s.nfile; k++) in |= !strcmp(F.s.file[k].path, now->file[i].path);
        if (in) continue;
        v[nv].f = &now->file[i]; v[nv].w = ""; v[nv++].back = 1;
    }
    for (int i = 0; i < nv; i++) {
        const struct own_file *f = v[i].f;
        np += f->kind == OWN_PROGRAM;
        na += f->kind == OWN_ADDON;
        core |= f->kind == OWN_CORE;
        core_back |= f->kind == OWN_CORE && v[i].back;
        abi |= (f->flags & OWN_F_ABI) != 0;
        comp |= !strcmp(f->path, "/usr/bin/dv-compositor");
        shell |= (f->flags & OWN_F_WINDOW) != 0;
        lin |= f->kind == OWN_ADDON && strstr(f->path, "/linux.ko") != 0;
    }
    F.nparts = nv; F.kern = core || na; F.core = core;
    for (int i = 0; i < F.s.nwith; i++) if (!in_now(F.s.with[i])) names_add(F.s.with[i]);
    if (!F.names[0]) for (int i = 0; i < F.s.nwith; i++) names_add(F.s.with[i]);
    if (F.taking) { const struct own_change *c = own_change_of(F.o, F.taking); ksnprintf(F.title, sizeof F.title, "Take back: \"%.80s\"", c ? c->name : "a change"); }
    else ksnprintf(F.title, sizeof F.title, "Change DeviOS: %.130s", F.names[0] ? F.names : "a change");
    if (!F.s.nfile) sb_put(w, "It was the last of your changes that is in: every part of DeviOS is its own again. The source of the change stays, so it can be put in again. If it was in the kernel's core, the rest of it goes with the next restart.", -1);
    else if (!nv) sb_put(w, "No part of DeviOS becomes another one by this. The source of the change stays, so it can be put in again.", -1);
    else {
        sb_put(w, core ? "This changes the core of DeviOS, the kernel" : na ? "This changes the kernel of DeviOS" : "This changes ", -1);
        if (core || na) sb_put(w, np ? ", and programs of it." : ".", -1);
        else {
            for (int i = 0; i < nv && i < 4; i++) sb_fmt(w, "%s%s", i ? ", " : "", v[i].w[0] ? v[i].w : v[i].f->path);
            sb_fmt(w, "%s. No part of the kernel.", nv > 4 ? " and more" : "");
        }
        if (core && F.live) sb_put(w, " It goes in while the computer runs, without a restart.", -1);
        else if (core_back) sb_put(w, " DeviOS's own core comes back with a restart after you clicked Keep.", -1);
        else if (core) sb_put(w, " It needs a restart, which you click for yourself. If the computer then hangs or shows no desktop, switch it off and on: the core from before starts again.", -1);
        else if (na) sb_put(w, " It goes in while the computer runs, without a restart. A mistake in it can stop the computer; after switching it off and on what was there before runs again.", -1);
        else if (comp) sb_put(w, " This is the program that draws the screen: every open window closes now. Save what you are working on first.", -1);
        else if (shell && np == 1) sb_put(w, " Its window closes and opens again with the same talk. No restart.", -1);
        else sb_put(w, " What of it runs starts anew. No restart.", -1);
    }
    if (F.twice) sb_put(w, " IT WRITES TO THE DRIVE: a mistake in it can damage your files, and going back does not mend them.", -1);
    if (F.strong == 2) sb_put(w, " It is one of the parts that keep DeviBuilder, apps and other programs from doing things you did not allow. With a mistake in it nothing may stop them any more.", -1);
    if (((core && !core_back) || lin) && F.strong != 2) sb_put(w, " Code in the kernel could also open the fence around your apps.", -1);
    if (comp) sb_put(w, " A changed one could also hide what a question like this really says.", -1);
    if (nv) sb_put(x, "What is replaced:\n", -1);
    for (int k = 0; k < 2; k++) for (int i = 0; i < nv; i++) {       /* what is new first */
        const struct own_file *f = v[i].f;
        int first = !(abi && f->kind == OWN_ADDON);
        if (first == k) continue;
        if (++shown > MOST) continue;
        const char *base = strrchr(f->path, '/'), *says = v[i].back ? "DeviOS's own comes back" : v[i].w;
        sb_fmt(x, "  %s%s%s%s%s%s%s\n", !v[i].back && (f->flags & OWN_F_DISK) ? "WRITES THE DRIVE: " : "", f->flags & OWN_F_PROTECTS ? "PROTECTS YOU: " : "", f->kind == OWN_CORE ? "the kernel's core" : f->kind == OWN_ADDON ? "add-on " : f->path,
               f->kind == OWN_ADDON && base ? base + 1 : "", says[0] ? "  (" : "", says, says[0] ? ")" : "");
    }
    if (shown > MOST) sb_fmt(x, "  and %d more\n", shown - MOST);
    if (stay) sb_fmt(x, "%d part%s of your earlier changes stay%s as %s.\n", stay, stay == 1 ? "" : "s", stay == 1 ? "s" : "", stay == 1 ? "it is" : "they are");
    if (abi) sb_put(x, "All add-ons of the kernel were built anew with it and go in and out together.\n", -1);
    if (F.keeper_out) sb_fmt(x, "%s\n", KEEPER_OUT);
    if (F.sources.n) { sb_put(x, "Source files that are different from DeviOS's:\n", -1); for (const char *l = F.sources.p; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : 0) { const char *z = strchr(l, '\n'); sb_fmt(x, "  %.*s\n", z ? (int)(z - l) : 0, l); } }
    if (!F.s.nfile) sb_put(x, "DeviOS's own files come back; none of yours is left.\n", -1);
    sb_fmt(x, "Build %d of the project DeviOS", F.build);
}

static void put_in(struct req *r, int how);
static void offer_show(void)
{
    if (F.keeper_out) say("%s", KEEPER_OUT);
    static const char twice[] = "Read this once more: this part writes to the drive. With a mistake in it files can be damaged or lost, also ones that you do not notice today, and no way back mends them. Is there a copy of what matters to you?";
    offer_words();
    int big = F.kern || F.twice;
    struct kcard k = { .title = F.title, .what = F.what.p, .exact = F.exact.p, .says = F.says.n ? F.says.p : 0, .yes = F.taking ? "Take it back" : "Put it in", .strong = F.strong == 2 ? 2 : big, .twice = F.twice ? twice : 0,
                       .undo = !F.s.nfile ? "" : F.core && !F.live ? "After the restart you are asked whether to keep it. Without your answer the next start is the core from before." :
                               "You are asked afterwards whether to keep it. Without an answer in a minute, or when it breaks, what was there before comes back by itself." };
    klog(KLOG_INFO, TAG ": an offer: %d parts, kernel %d, protects %d, drive %d, live %d", F.nparts, F.kern, F.strong == 2, F.twice, F.live);
    req_ask(F.r, &k, put_in);
}

static void say_state(int id, int st, const char *t)
{
    struct kp_w w = { 0 };
    if (!V.pid || V.asked) { if (t && *t) say("%s", t); return; }
    kp_u(&w, (uint32_t)id); kp_u(&w, (uint32_t)st); kp_t(&w, t ? t : "", -1);
    kp_send(&K, K_STATE, 0, &w);
}

/* ------------------------------------------------------------ the kit's steps before a card: is it the newest DeviOS, the names, the record */
static struct sb names;
static int nothing_new(void)                                 /* 1: every file is the one that runs, and none goes */
{
    const struct own_set *now = own_set_of(F.o, F.o->now);
    for (int i = 0; i < F.s.nfile; i++) if (!F.same[i]) return 0;
    return now && now->nfile == F.s.nfile;
}
static void offer_built(struct req *r, int rc)
{
    (void)rc;
    if (F.r != r) return;
    int empty = !kit_ok(&r->out) ? 0 : !strstr(r->out.p, "\nfile ") && strncmp(r->out.p, "file ", 5), n = kit_num(&r->out, "build=");
    if (!kit_ok(&r->out)) { offer_no(-EPERM, why_of(&r->out)); return; }
    if (F.build && n != F.build) { offer_no(-ESTALE, "The source was changed after that build: build it again first."); return; }
    F.build = n;
    char *t = kstrdup(r->out.p);
    const char *why = t ? offer_read(t) : "There is no memory.";
    kmfree(t);
    if (!why) changes_in(names.p, devios_build());
    if (!why) for (int i = 0; i < F.s.nwith; i++) if (!own_change_of(F.o, F.s.with[i])) why = "The names of the changes in it could not be read.";
    if (!why && empty && !(F.taking && F.o->now)) why = "Nothing in it is different from DeviOS yet.";
    if (!why && !F.taking && nothing_new()) why = "Nothing in it is different from what runs now.";
    if (why) { offer_no(-EPERM, why); return; }
    offer_show();
}
static void offer_changes(struct req *r, int rc)
{
    if (F.r != r) return;
    if (!kit_ok(&r->out)) { char t[300]; strlcpy(t, why_of(&r->out), sizeof t); (void)rc; offer_no(-EIO, t); return; }
    sb_free(&names);
    names = r->out;
    memset(&r->out, 0, sizeof r->out);
    r->j.line = 0;
    src_job(r, "built", 0, 0, 0, 0, 60000, offer_built);
}
static void offer_opened(struct req *r, int rc)
{
    if (F.r != r) return;
    (void)rc;
    if (kit_num(&r->out, "behind=") == 1) { offer_no(-EPERM, "DeviOS got an update since. Bring your changes over to it first, then build and offer them again."); return; }
    if (!kit_ok(&r->out)) { char t[300]; strlcpy(t, why_of(&r->out), sizeof t); offer_no(-EIO, t); return; }
    sb_free(&r->out);
    src_job(r, "changes", 0, 0, 0, 0, 60000, offer_changes);
}
static int offer_start(struct req *r, int build, const char *says, int taking)
{
    if (F.r || F.o || pj.pid) { req_end(r, -EBUSY, 0, "One change of DeviOS at a time."); return 0; }
    if (building) { req_end(r, -EBUSY, 0, "DeviOS's parts are being built still."); return 0; }
    memset(&F, 0, sizeof F);
    if (!(F.o = kzalloc(sizeof *F.o))) { req_end(r, -ENOMEM, 0, "There is no memory."); return 0; }
    F.r = r;
    F.build = build;
    F.taking = taking;
    for (int i = 0, l; says[i] && F.says.n < 1500; i += l) { /* only what can be seen */
        uint32_t cp;
        l = KMAX(utf8_decode(says + i, strlen(says + i), &cp), 1);
        sb_put(&F.says, says[i] == '\n' || plain_text(says + i, l, 0) ? says + i : " ", says[i] == '\n' || plain_text(says + i, l, 0) ? l : 1);
    }
    r->j.line = 0;
    src_job(r, "open", 0, 0, 0, 0, 900000, offer_opened);
    return 0;
}
void os_gone(struct req *r)                                  /* kp_ask.c: this request is over, however */
{
    static struct job again;
    if (r->type == W_KIT && r->op == KK_BUILD && !strcmp(r->proj, KP_DEVIOS)) building = 0;
    if (U.r == r) U.r = 0;
    if (F.r != r) return;
    F.r = 0;
    if (pj.pid) return;                                      /* the owner said yes: it goes on */
    if (F.taking) {                                          /* it stays after all: into the source again */
        char n[16], *av[] = { (char *)KIT, (char *)KIT_OS, (char *)"again", n, 0 };
        ksnprintf(n, sizeof n, "%d", F.taking);
        job_start(&again, av);
    }
    offer_free(0);
}

/* ------------------------------------------------------------ putting it in: own.c, in a copy of this process without windows */
static int out_line(const char *fmt, ...)
{
    char b[500];
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    int n = kvsnprintf(b, sizeof b, fmt, ap);
    __builtin_va_end(ap);
    n = KMIN(n, (int)sizeof b - 1);
    for (int o = 0; o < n; ) { long w = dv_write(1, b + o, (size_t)(n - o)); if (w <= 0) break; o += (int)w; }
    return 0;
}
static void prog_line(int pct, const char *t) { out_line("progress %d %s\n", KMAX(pct, 0), t ? t : ""); }

/* The change may stop the desktop and us with it.  Somebody without a window waits until dv-recovery says that it runs, and starts DeviBuilder's keeper
 * again to ask, should it be gone */
static void ask_later(int g)
{
    if (dv_syscall(57, 0, 0, 0, 0, 0, 0)) return;            /* fork */
    dv_syscall(112, 0, 0, 0, 0, 0, 0);                       /* setsid */
    dv_close(1);
    struct own *o = kzalloc(sizeof *o);
    char w[200];
    for (int i = 0; o && i < 80; i++) {
        dv_sleep_ms(500);
        if (own_read(o, w, sizeof w) || o->trial != g) break;
        int asks = 0;
        for (int k = 0; k < o->nchange; k++) asks |= o->change[k].state == OWN_ASKING;
        if (!asks) continue;
        char *av[] = { (char *)"/usr/bin/app", (char *)"launch", (char *)"devibuilder", (char *)"--own-ask", 0 };
        dv_sleep_ms(1500);
        dv_syscall(59, (long)av[0], (long)av, (long)dv_environ, 0, 0, 0);
        break;
    }
    dv_exit_group(0);
}

static int put_child(void *arg)
{
    char why[300] = "";
    int what = (int)(uintptr_t)arg, r;
    struct own *o = F.o;
    if (what == 1) {
        r = F.s.nfile ? own_put(o, &F.s, prog_line, why, sizeof why) : own_back(o, 0, OWN_TAKEN_BACK, prog_line, why, sizeof why);
        if (r == 0 && F.s.nfile) ask_later(F.s.id);
    } else if (what == 4) r = own_all_back(prog_line, why, sizeof why);
    else {
        if (!(o = kzalloc(sizeof *o)) || (r = own_read(o, why, sizeof why))) r = o ? r : -ENOMEM;
        else r = what == 2 ? own_kept(o, why, sizeof why) : o->trial ? own_back(o, o->now, OWN_GIVEN_UP, prog_line, why, sizeof why) : 0;
    }
    out_line(r < 0 ? "result failed %s\n" : "result ok restart=%d\n", r < 0 ? (void *)(why[0] ? why : kstrerror(-r)) : (void *)(uintptr_t)r);
    return r < 0;
}
static void own_line(struct job *j, char *l)
{
    (void)j;
    if (F.r) req_line(F.r, l);
    if (!strncmp(l, "result ", 7)) sb_fmt(&pout, "%s\n", l);
}
static int own_do(int what, void (*end)(struct job *j, int rc))
{
    if (pj.pid) return -EBUSY;
    sb_free(&pout);
    pj.line = own_line;
    pj.end = end;
    pj.limit_ms = 0;                                         /* never stopped in the middle */
    return job_fork(&pj, put_child, (void *)(uintptr_t)what);
}

static void put_over(struct job *j, int rc)
{
    struct req *r = F.r;
    char w[400], title[160];
    int ok = kit_ok(&pout), restart = kit_num(&pout, "restart=") == 1, g = F.s.nfile ? F.s.id : 0, win = F.window[0] != 0, stays = F.has_window, n = 0;
    (void)j; (void)rc;
    strlcpy(title, F.title, sizeof title);
    hist_own(ok ? "done" : "failed", title, F.exact.p ? F.exact.p : "");
    if (ok && win && (n = ver_new(F.window, F.names, g)) < 0) {
        klog(KLOG_ERR, TAG ": the changed window could not be kept (%s)", kstrerror(-n));
        ok = 0;
        own_do(3, 0);
        strlcpy(w, "The changed DeviBuilder could not be written down. Is the disk full?", sizeof w);
    } else ksnprintf(w, sizeof w, "It did not go in, and what was there is there again: %s", ok ? "" : why_of(&pout));
    F.r = 0;
    offer_free(ok || pj.pid);
    if (r) req_end(r, ok ? 0 : -EIO, (uint32_t)g, ok ? "" : w);
    else if (!ok) say("%s", w);
    if (ok && g) trial_begin(g, restart, n);
    else if (ok) say(restart ? "It is taken back. A restart is needed for the rest of it." : "It is taken back. DeviOS is as it came.");
    if (ok && !win && !stays) ver_none();                    /* what is in now has no window of its own: DeviOS's own one again */
}
static void put_in(struct req *r, int how)
{
    (void)r; (void)how;
    int e = own_do(1, put_over);
    if (e) offer_no(e, "It could not be started. Try again in a moment.");
}

/* ------------------------------------------------------------ "Keep it?" */
static struct { int g, restart, window, asked, answered, out, full, fails, stop, over; uint64_t t, last, next; char name[90]; } T;       /* out: the set is the one before without `name` */
/* Full mode keeps by itself at most
 * OWN_KEEP_TRIES times, own_keep_gap() apart; then the window hears why once and nothing is tried by itself any more (`stop`).  A set whose changes
 * dv-recovery gave up is never kept by itself (`over`: it waits for the restart that brings the core before) */

static int new_core(struct own *o, const struct own_set *s)  /* 1: its core is another one than the kept changes have */
{
    const struct own_set *n = own_set_of(o, o->now);
    int same = 0;
    for (int i = 0; s && i < s->nfile; i++) if (s->file[i].kind == OWN_CORE) {
        for (int k = 0; n && k < n->nfile; k++) same |= n->file[k].kind == OWN_CORE && !strcmp(n->file[k].sha, s->file[i].sha);
        return !same;
    }
    return 0;
}
static void name_of_set(struct own *o, int g)
{
    struct own_set *s = own_set_of(o, g), *now = own_set_of(o, o->now);
    int fresh = 0;
    T.name[0] = 0;
    T.out = 0;
    for (int i = 0; s && i < s->nwith; i++) {
        int was = 0;
        for (int k = 0; now && k < now->nwith; k++) was |= now->with[k] == s->with[i];
        struct own_change *c = own_change_of(o, s->with[i]);
        if (c && !was && !fresh++) strlcpy(T.name, c->name, sizeof T.name);
    }
    if (fresh > 1) {
        char t[64];
        strlcpy(t, T.name, sizeof t);
        ksnprintf(T.name, sizeof T.name, "%s and %d more", t, fresh - 1);
    }
    for (int i = 0; s && now && !T.name[0] && i < now->nwith; i++) {
        int stays = 0;
        for (int k = 0; k < s->nwith; k++) stays |= s->with[k] == now->with[i];
        struct own_change *c = own_change_of(o, now->with[i]);
        if (c && !stays) { strlcpy(T.name, c->name, sizeof T.name); T.out = 1; }
    }
    if (!T.name[0]) strlcpy(T.name, "The change", sizeof T.name);
}
static void states_say(struct own *o, int g, const char *t)  /* the first one has the sentence */
{
    struct own_set *s = own_set_of(o, g);
    for (int i = 0; s && i < s->nwith; i++) { struct own_change *c = own_change_of(o, s->with[i]); if (c) { say_state(c->id, c->state, t); t = ""; } }
    if (!s) say("%s", t);
}

static void news_say(struct own *o, const char *t)           /* as a change's state, so that the window asks for the whole list again */
{
    if (o && o->nchange) say_state(o->change[0].id, o->change[0].state, t); else say("%s", t);
}

static void kept_over(struct job *j, int rc)
{
    (void)j; (void)rc;
    int ok = kit_ok(&pout), restart = kit_num(&pout, "restart=") == 1, again = 0;
    char t[600], x[200];
    struct own *o = kzalloc(sizeof *o);
    if (!ok) {
        int gap = T.full ? own_keep_gap(++T.fails) : -1;     /* by itself: a little later, at most OWN_KEEP_TRIES times */
        again = gap >= 0;
        if (T.fails <= 1) klog(KLOG_INFO, TAG ": set %d: not kept: %.200s%s", T.g, why_of(&pout), again ? " (tried again by itself, at most twice)" : "");
        if (T.full && !again) T.stop = 1;
        T.next = clock_ms() + (uint64_t)KMAX(gap, 0);
        T.answered = 0;
    } else klog(KLOG_INFO, TAG ": set %d: kept", T.g);
    if (again) { kmfree(o); return; }                        /* the window hears it once, at the end */
    if (ok) ksnprintf(t, sizeof t, T.out ? "\"%s\" is taken back.%s" : "\"%s\" stays.%s", T.name, restart ? " A restart is needed for the rest of it." : "");
    else ksnprintf(t, sizeof t, T.stop ? "\"%s\" could not be kept: %s. It is not tried again by itself. Without a Keep what was there before comes back by itself (a changed core with the next restart)." : "\"%s\" could not be kept: %s", T.name, why_of(&pout));
    if (T.full) hist_own(ok ? "done" : "failed", "Kept by itself, it runs", T.name);
    if (o && !own_read(o, x, sizeof x)) states_say(o, T.g, t); else say("%s", t);
    kmfree(o);
    if (ok) memset(&T, 0, sizeof T);
}
static void back_over(struct job *j, int rc)
{
    (void)j; (void)rc;
    int ok = kit_ok(&pout), restart = kit_num(&pout, "restart=") == 1;
    char t[400], x[200];
    struct own *o = kzalloc(sizeof *o);
    if (ok && T.out) ksnprintf(t, sizeof t, restart ? "\"%s\" is in again after the next restart." : "\"%s\" is in again.", T.name);
    else if (ok) ksnprintf(t, sizeof t, restart ? "\"%s\" is taken back with the next restart." : "\"%s\" is taken back: what was there before runs again.", T.name);
    else ksnprintf(t, sizeof t, "\"%s\" could not be taken back: %s. In Recovery \"Start without my own changes\" does it.", T.name, why_of(&pout));
    news_say(o && !own_read(o, x, sizeof x) ? o : 0, t);
    kmfree(o);
    memset(&T, 0, sizeof T);
}
#define FULL_MS      5000                                    /* Full mode: so long after dv-recovery said that all of it runs, */
#define FULL_CORE_MS 20000                                   /* and a new core.  Until then it is taken back when something of it ends */
static void answered(int how, void *arg)
{
    (void)arg;
    if (!T.g || T.answered) return;
    if (how == CARD_LATE || how == CARD_GONE) return;        /* dv-recovery takes it back, a moment later */
    T.answered = 1;
    if (own_do(how == CARD_YES ? 2 : 3, how == CARD_YES ? kept_over : back_over)) T.answered = 0;
}
void os_window_kept(int kept) { if (T.g && T.window) answered(kept ? CARD_YES : CARD_NO, 0); }
int os_keep_left(void) { return T.g && T.asked ? KMAX((OWN_KEEP_MS - 4000 - (int)(clock_ms() - T.t)) / 1000, 10) : KP_KEEP_MS / 1000; }

static void restart_yes(int how, void *arg)
{
    static struct job j;
    char *av[] = { (char *)"/usr/bin/reboot", 0 };
    (void)arg;
    if (how == CARD_YES && job_start(&j, av)) say("The restart did not work. Restart from the Start menu.");
}

static void trial_begin(int g, int restart, int window)
{
    struct own *o = kzalloc(sizeof *o);
    char w[200];
    memset(&T, 0, sizeof T);
    T.g = g;
    T.restart = restart;
    T.window = window;
    if (!o || own_read(o, w, sizeof w)) { kmfree(o); return; }
    name_of_set(o, g);
    states_say(o, g, "");
    kmfree(o);
    if (!restart) return;
    if (os_full()) {                                         /* dv-software restarts by its rules (sw_hold.c, own_waits) */
        say("\"%.60s\" waits for a restart. It comes by itself when nobody uses the computer, unless restarts are only offered (Settings). Or restart from Start.", T.name);
        hist_own("done", "A changed core waits for the next restart", T.name);
        return;
    }
    ksnprintf(w, sizeof w, T.out ? "The core without \"%s\" lies ready beside the one that runs." : "The changed core (\"%s\") lies ready beside the one that runs.", T.name);
    struct kcard k = { .title = "Restart now?", .what = "Everything that is open closes: save what you are working on first. After the start you are asked whether to keep it. If the computer hangs or shows no desktop, switch it off and on: then the core from before runs.",
                       .exact = w, .yes = "Restart now", .no = "Later", .strong = 1, .done = restart_yes, .arg = &T };
    card_open(&k);
}

static void trial_tick(void)
{
    uint64_t now = clock_ms();
    char w[300];
    if (!T.g || pj.pid || now - T.last < 700) return;
    T.last = now;
    struct own *o = kzalloc(sizeof *o);
    if (!o || own_read(o, w, sizeof w)) { kmfree(o); return; }
    if (o->trial != T.g) {                                   /* dv-recovery has taken it back, or somebody kept it */
        int kept = o->now == T.g;
        ksnprintf(w, sizeof w, T.out ? (kept ? "\"%s\" is taken back." : "\"%s\" is in again: without it DeviOS did not run as it should, or nobody said Keep.") : kept ? "\"%s\" stays." : os_full() ? "\"%s\" was taken back by itself: it did not run as it should. What was there before runs again." : "\"%s\" was taken back by itself: it did not run as it should, or nobody said Keep. What was there before runs again.", T.name);
        klog(KLOG_INFO, TAG ": set %d: %s", T.g, kept ? "is kept" : "was given up");
        card_drop(&T);
        if (!kept && os_full()) hist_own("done", "Taken back by itself, it did not run as it should", T.name);
        if (T.window && !kept) ver_back("the change it belongs to was taken back.");
        memset(&T, 0, sizeof T);
        for (int i = 0; i < o->nchange; i++) if (o->change[i].state == OWN_GIVEN_UP || kept) { say_state(o->change[i].id, o->change[i].state, w); w[0] = 0; }
        if (w[0]) news_say(o, w);
        kmfree(o);
        return;
    }
    struct own_set *s = own_set_of(o, T.g);
    int asks = 0, core = 0, is = own_trial_is(o, T.g);
    for (int i = 0; s && i < s->nwith; i++) { struct own_change *c = own_change_of(o, s->with[i]); asks |= c && c->state == OWN_ASKING; }
    if (is == OWN_GIVEN_UP) {                                    /* dv-recovery gave it up; the record keeps `trial` until the restart (own.h) */
        if (!T.over) {
            T.over = 1;
            card_drop(&T);
            klog(KLOG_INFO, TAG ": set %d: given up, not kept", T.g);
            ksnprintf(w, sizeof w, new_core(o, s) ? "\"%s\" was given up: it did not run as it should. It is not kept; the next restart brings the core from before." : "\"%s\" was given up: it did not run as it should. It is not kept.", T.name);
            states_say(o, T.g, w);
        }
        kmfree(o);
        return;
    }
    core = new_core(o, s);
    if (T.asked && T.full && !T.window && !T.answered && !T.stop && is == OWN_ASKING && now >= T.next && os_full() && now - T.t > (core && T.restart ? FULL_CORE_MS : FULL_MS)) answered(CARD_YES, 0);
    if (!asks || T.asked) { kmfree(o); return; }
    T.asked = 1;
    T.t = now;
    T.full = os_full();
    states_say(o, T.g, T.full ? "It is in and runs. Full mode: it stays by itself if it goes on like that." : "");
    kmfree(o);
    if (T.window) { if (ver_try(T.window)) { T.window = 0; answered(CARD_NO, 0); } return; }
    if (T.full) return;                                      /* nobody is asked: above, in a moment */
    char title[140];
    ksnprintf(title, sizeof title, T.out ? "Keep DeviOS without \"%s\"?" : "Keep \"%s\"?", T.name);
    struct kcard k = { .title = title, .what = core ? "The computer runs with your changed core. Use it for a moment: files, sound, the network." : T.out ? "It is taken out, and your other changes were built anew without it. Look whether all is as you want it." : "It is in and runs. Look whether it is as you wanted it.", .exact = "", .yes = "Keep", .no = "Go back",
                       .undo = T.out ? "Its source stays in DeviBuilder's project DeviOS." : "It can also be taken back later, in DeviBuilder's project DeviOS.", .keep = (core && T.restart ? OWN_KEEP_CORE_MS - 15000 : OWN_KEEP_MS - 4000) / 1000, .done = answered, .arg = &T };
    if (card_open(&k)) klog(KLOG_ERR, TAG ": \"Keep it?\" could not be asked");
}

/* At the start, and when a boot job or put_child() asks: is something on trial? */
void os_begin(void)
{
    struct own *o = kzalloc(sizeof *o);
    char w[300];
    if (T.g || !o) { kmfree(o); return; }
    int e = own_read(o, w, sizeof w);
    if (e == -EPROTO) say("The record of your own changes of DeviOS is damaged. Recovery's \"Start without my own changes\" puts everything back.");
    if (!e && o->trial) {
        struct own_set *s = own_set_of(o, o->trial);
        T.g = o->trial;
        T.restart = new_core(o, s);
        name_of_set(o, T.g);
    }
    kmfree(o);
}
int os_begin_needed(void)                                    /* the boot job: 1 when somebody has to be asked */
{
    struct own *o = kzalloc(sizeof *o);
    char w[200];
    int r = o && !own_read(o, w, sizeof w) && o->trial;
    kmfree(o);
    return r;
}
/* An update of DeviOS that leaves this keeper and its window alone still makes the owner's changes wait: the open window hears it, not only the next one */
static void update_tick(void)
{
    static uint64_t last, was;
    static int waited = -1;
    struct vfs_stat st;
    uint64_t now = clock_ms();
    if (T.g || pj.pid || F.o || now - last < 900) return;
    last = now;
    uint64_t is = vfs_stat(OWN_RECORD, &st) ? 1 : (uint64_t)st.mtime ^ st.ino << 40 ^ st.size << 34;
    if (is == was) return;
    was = is;
    struct own *o = kzalloc(sizeof *o);
    char w[200];
    int n = 0;
    if (o && !own_read(o, w, sizeof w)) for (int i = 0; i < o->nchange; i++) n += o->change[i].state == OWN_BEHIND;
    if (waited >= 0 && n > waited) {
        const char *t = "DeviOS got an update. Your changes of it are out for now and wait to be brought over to the new one.";
        klog(KLOG_INFO, TAG ": an update of DeviOS: %d changes wait", n);
        for (int i = 0; i < o->nchange; i++) if (o->change[i].state == OWN_BEHIND) { say_state(o->change[i].id, OWN_BEHIND, t); t = ""; }
    }
    waited = n;
    kmfree(o);
}

int os_busy(void) { return pj.pid || F.o || (T.g && !T.over && !(T.restart && !T.asked)); }
static uint64_t fence_ask_at;                                /* the switch for the fence was turned: "Restart DeviBuilder now?" when no card stands there */
static void fence_tick(void);
void os_tick(void) { job_tick(&pj); trial_tick(); update_tick(); fence_tick(); }

int os_flags(void)
{
    struct own *o = kzalloc(sizeof *o);
    char w[200];
    int f = (os_protects() ? KH_PROTECT : 0) | (os_full() ? KH_FULL : 0) | (os_unfenced() ? KH_UNFENCED : 0);
    if (o && !own_read(o, w, sizeof w)) for (int i = 0; i < o->nchange; i++) if (o->change[i].state == OWN_BEHIND) f |= KH_BEHIND;
    kmfree(o);
    return f;
}

/* ------------------------------------------------------------ taking back, bringing over, the list */
static void merge_say(struct req *r)                         /* "FILE same|merged|clash" lines go on */
{
    struct sb o = { 0 };
    for (const char *l = r->out.p, *e; l && *l; l = e ? e + 1 : 0) {
        e = strchr(l, '\n');
        int n = e ? (int)(e - l) : (int)strlen(l);
        if ((n > 5 && !strncmp(l + n - 5, " same", 5)) || (n > 7 && !strncmp(l + n - 7, " merged", 7)) || (n > 6 && !strncmp(l + n - 6, " clash", 6))) sb_fmt(&o, "%.*s\n", n, l);
    }
    req_text(r, o.p, o.n);
    sb_free(&o);
}
static void merge_end(struct req *r, int rc)
{
    int n = kit_num(&r->out, "clashes=");
    if (!kit_ok(&r->out)) { plain_end(r, rc); return; }
    if (r->type == W_BRING) behind = 0;
    merge_say(r);
    req_end(r, 0, n > 0 ? (uint32_t)n : 0, "");
}
static void back_built(struct req *r, int rc)
{
    int id = r->n;
    building = 0;
    (void)rc;
    if (!kit_ok(&r->out)) { req_end(r, -EIO, 0, "The change is out of the source, but what is left does not build. Mend it, then build and offer it."); return; }
    sb_free(&r->out);
    offer_start(r, 0, "", id);
}
static void back_done(struct req *r, int rc)
{
    if (!kit_ok(&r->out)) {
        if (kit_num(&r->out, "clashes=") < 1 && !strstr(why_of(&r->out), "clashes=")) { plain_end(r, rc); return; }
        sb_free(&r->out);
        char n[16];
        ksnprintf(n, sizeof n, "%d", r->n);
        src_job(r, "back", n, "--marks", 0, 0, 60000, merge_end);
        return;
    }
    merge_say(r);
    struct own *o = kzalloc(sizeof *o);
    char w[200];
    int in = 0;
    if (o && !own_read(o, w, sizeof w)) { struct own_set *s = own_set_of(o, o->now); for (int i = 0; s && i < s->nwith; i++) in |= s->with[i] == r->n; }
    kmfree(o);
    if (!in) { req_end(r, 0, 0, "It was not in DeviOS, only in the source."); return; }
    sb_free(&r->out);
    sb_free(&last);
    building = 1;
    r->j.line = osb_line;
    if (src_job(r, "build", 0, 0, 0, 0, 3600000, back_built)) building = 0;
}
static void all_over(struct job *j, int rc)
{
    struct req *r = F.r;
    int ok = kit_ok(&pout), restart = kit_num(&pout, "restart=") == 1;
    char w[400];
    (void)j; (void)rc;
    ksnprintf(w, sizeof w, "It did not work: %s. In Recovery \"Start without my own changes\" does the same.", ok ? "" : why_of(&pout));
    hist_own(ok ? "done" : "failed", "Take back all changes of DeviOS", "every part is DeviOS's own again");
    F.r = 0;
    offer_free(1);
    memset(&T, 0, sizeof T);
    if (r) req_end(r, ok ? 0 : -EIO, 0, ok ? "" : w); else if (!ok) say("%s", w);
    if (ok) say(restart ? "DeviOS is as it came, with the next restart. The source of your changes stays." : "DeviOS is as it came. The source of your changes stays.");
    if (ok && V.ver) window_end("DeviOS's own DeviBuilder comes back");
}
static void all_yes(struct req *r, int how)
{
    (void)how;
    if (F.o || pj.pid || !(F.o = kzalloc(sizeof *F.o))) { req_end(r, -EBUSY, 0, "One change of DeviOS at a time."); return; }
    F.r = r;
    if (own_do(4, all_over)) offer_no(-EIO, "It could not be started. Try again in a moment.");
}
static void changes_end(struct req *r, int rc)
{
    struct own *o = kzalloc(sizeof *o);
    struct kp_w w = { 0 }, b = { 0 };
    char t[200];
    int n = 0, open = kit_num(&r->out, "open="), rel = devios_build();
    if (!kit_ok(&r->out) || !o) { kmfree(o); plain_end(r, rc); return; }
    if (own_read(o, t, sizeof t)) memset(o, 0, sizeof *o);
    struct own_set *now = own_set_of(o, o->now), *try_ = own_set_of(o, o->trial);
    for (char *l = r->out.p, *e; l && *l; l = e ? e + 1 : 0) {
        if ((e = strchr(l, '\n'))) *e = 0;
        char *q = strncmp(l, "change ", 7) ? 0 : strchr(l, '"'), *z = q ? strrchr(q + 1, '"') : 0;
        int id = q ? (int)kstrtol(l + 7, 0, 10) : 0, kinds = 0, fl = 0, out = q ? strstr(l, " out ") != 0 && strstr(l, " out ") < q : 0;
        if (!z || id < 1 || n == OWN_MAXCHANGE) continue;
        *z = 0;
        const struct own_change *c = own_change_of(o, id);
        for (int k = 0; k < 2; k++) {
            const struct own_set *s = k ? try_ : now;
            int in = 0;
            for (int i = 0; s && i < s->nwith; i++) in |= s->with[i] == id;
            for (int i = 0; in && i < s->nfile; i++) { kinds |= 1 << s->file[i].kind; fl |= s->file[i].flags; }
        }
        kp_u(&b, (uint32_t)id);
        kp_t(&b, name_plain(q + 1, 79) ? q + 1 : "A change", -1);
        kp_u(&b, (uint32_t)(c ? c->state : out ? OWN_TAKEN_BACK : OWN_MADE));
        kp_u(&b, (uint32_t)kinds); kp_u(&b, (uint32_t)fl); kp_u(&b, (uint32_t)(c ? c->build : rel));
        n++;
    }
    kp_u(&w, open > 0 ? (uint32_t)open : 0);
    kp_u(&w, (uint32_t)n);
    if (b.n) { char *m = krealloc(w.p, w.n + b.n); if (m) { memcpy(m + w.n, b.p, b.n); w.p = m; w.n += b.n; w.cap = w.n; } else w.bad = 1; }
    kmfree(b.p);
    if (r->id) kp_send(&K, K_CHANGES, r->id, &w); else kmfree(w.p);
    kmfree(o);
    req_end(r, 0, (uint32_t)n, "");
}

/* ------------------------------------------------------------ what was given up, or got a No, does not go along with the next change: before one is
 * named, taken back or brought over, the source of such ones is taken out (`back`).  Named again by its number a change is put in again (`again`) */
static int refused[OWN_MAXCHANGE], set_aside[OWN_MAXCHANGE];                  /* numbers, 0: free */
static int in_list(const int *l, int id) { for (int i = 0; i < OWN_MAXCHANGE; i++) if (l[i] == id) return 1; return 0; }
static void list_del(int *l, int id) { for (int i = 0; i < OWN_MAXCHANGE; i++) if (l[i] == id) l[i] = 0; }
static void list_add(int *l, int id)
{
    if (in_list(l, id)) return;
    for (int i = 0; i < OWN_MAXCHANGE; i++) if (!l[i]) { l[i] = id; return; }
    l[id % OWN_MAXCHANGE] = id;
}
void os_refused(struct req *r)                              /* kp_ask.c: a card was not agreed to */
{
    if (F.r != r || F.taking || !F.o) return;
    for (int i = 0; i < F.s.nwith; i++) if (!in_now(F.s.with[i])) list_add(refused, F.s.with[i]);
}

static int next_aside(int but)
{
    struct own *o = kzalloc(sizeof *o);
    char w[200];
    int id = 0;
    if (o && !own_read(o, w, sizeof w)) {
        const struct own_set *now = own_set_of(o, o->now);
        for (int i = 0; i < o->nchange && !id; i++) {
            const struct own_change *c = &o->change[i];
            int in = 0;
            for (int k = 0; now && k < now->nwith; k++) in |= now->with[k] == c->id;
            if (!in && c->id != but && c->state == OWN_GIVEN_UP && !in_list(set_aside, c->id)) id = c->id;
        }
    }
    kmfree(o);
    for (int i = 0; i < OWN_MAXCHANGE && !id; i++) if (refused[i] && refused[i] != but && !in_list(set_aside, refused[i])) id = refused[i];
    return id;
}
static void aside_go(struct req *r);
static void aside_done(struct req *r, int rc)
{
    (void)rc;
    klog(KLOG_INFO, TAG ": change %d is not in DeviOS: its source %s", r->op, kit_ok(&r->out) ? "waits outside now" : strstr(why_of(&r->out), "already") ? "is out" : "could not be taken out");
    sb_free(&r->out);
    aside_go(r);
}
static void again_done(struct req *r, int rc)
{
    char n[16];
    if (!kit_ok(&r->out)) { plain_end(r, rc); return; }
    sb_free(&r->out);
    list_del(set_aside, r->n);
    ksnprintf(n, sizeof n, "%d", r->n);
    src_job(r, "change", n, 0, 0, 0, 60000, change_end);
}
static void change_named(struct req *r, int rc)
{
    char n[16];
    if (kit_ok(&r->out) || !strstr(why_of(&r->out), "is taken back")) { if (kit_ok(&r->out)) list_del(refused, r->n); change_end(r, rc); return; }
    sb_free(&r->out);
    list_del(refused, r->n);
    ksnprintf(n, sizeof n, "%d", r->n);
    src_job(r, "again", n, 0, 0, 0, 60000, again_done);
}
static void aside_go(struct req *r)                         /* r->n: the change it is about, 0 a new one or all; then what was asked for */
{
    char n[16];
    int id = building || F.o || T.g ? 0 : next_aside(r->n);
    if (id) {
        list_add(set_aside, id);
        r->op = id;
        ksnprintf(n, sizeof n, "%d", id);
        src_job(r, "back", n, 0, 0, 0, 60000, aside_done);
        return;
    }
    ksnprintf(n, sizeof n, "%d", r->n);
    if (r->type == W_CHANGE && r->n) src_job(r, "change", n, 0, 0, 0, 60000, change_named);
    else if (r->type == W_CHANGE) src_job(r, "change", "new", r->s, 0, 0, 60000, change_end);
    else if (r->type == W_BRING) src_job(r, "bring", 0, 0, 0, 0, 900000, merge_end);
    else src_job(r, "back", n, 0, 0, 0, 60000, back_done);
}

/* ------------------------------------------------------------ "Undo all DeviBuilder changes to DeviOS" (undo-all).  The list and the doing are dv-recovery's
 * (user/recovery/rec_undo.c: `dv-recovery own-back --list`, `--yes`): one way for DeviBuilder, Settings (`dv-builder --undo-all`), Recovery and a Terminal.
 * Here only the question, on our own card: one for all of it, and one more when it ends the owner's model.  Taking the undo back (`--undo-back`) is ours,
 * because only the keeper may let the kernel take an add-on or a core of the owner's (own.h, the second list): it is put in as a change on trial. */
static void undo_end(int rc, const char *t)                  /* to the one who asked, or in a window of its own */
{
    if (U.r) req_end(U.r, rc, 0, t);
    else if (t && *t && rc != -ECANCELED) show_text(UNDO_TITLE, t);
    U.r = 0;
}
static void undo_line(struct job *j, char *l) { (void)j; if (U.r && l[0]) { char t[200]; ksnprintf(t, sizeof t, "progress 0 %.150s", l); req_line(U.r, t); } sb_fmt(&pout, "%s\n", l); }
static void undo_over(struct job *j, int rc)
{
    (void)j;
    const char *o = pout.p ? pout.p : "";
    char t[1200];
    int ok = rc == 0 || rc == 3;
    hist_own(ok ? "done" : "failed", UNDO_TITLE, U.list.p ? U.list.p : "");
    const char *w = strstr(o, "These add-ons are DeviOS's");
    const char *e = strstr(o, "Not everything could be put back: ");
    if (ok) ksnprintf(t, sizeof t, "%s%.*s%s\nApps you made with DeviBuilder stay. A copy of what was undone is kept: \"Take the undo back\" puts it in again (Settings > Recovery, or dv-builder --undo-back).",
                      rc == 3 ? "Done. Some of it counts from the next start: restart when you like. DeviOS does not restart by itself.\n" : "Done. DeviOS is as it came.\n",
                      w ? (int)(strchr(w, '\n') ? strchr(w, '\n') - w : (long)strlen(w)) : 0, w ? w : "", w ? "\n" : "");
    else ksnprintf(t, sizeof t, "Not everything could be put back. %.600s\nRecovery's \"" UNDO_TITLE "\" does the same and goes on where it stopped.", e ? e + 35 : o);
    klog(ok ? KLOG_NOTICE : KLOG_ERR, TAG ": undo all DeviBuilder changes: %s (dv-recovery says %d)", ok ? "done" : "failed", rc);
    memset(&T, 0, sizeof T);
    struct req *r = U.r;
    U.r = 0;
    if (r) req_end(r, ok ? 0 : -EIO, 0, ok ? "" : t);
    if (ok) say("%s", t);
    show_text(UNDO_TITLE, t);
    if (ok && V.ver) window_end("DeviOS's own DeviBuilder comes back");
}
static void undo_go(int model)
{
    char *av[] = { (char *)"/usr/bin/dv-recovery", (char *)"own-back", (char *)"--yes", (char *)(model ? "--end-model" : 0), 0 };
    if (pj.pid || F.o) { undo_end(-EBUSY, "Wait until what goes on with DeviOS is done."); return; }
    sb_free(&pout);
    pj.line = undo_line;
    pj.end = undo_over;
    pj.limit_ms = 0;                                         /* never stopped in the middle */
    klog(KLOG_NOTICE, TAG ": undo all DeviBuilder changes: the owner said yes%s", model ? ", the model ends too" : "");
    if (job_start(&pj, av)) undo_end(-EIO, "dv-recovery could not be started. Recovery's screen has the same entry.");
}
static void undo_model_yes(int how, void *arg) { (void)arg; if (how == CARD_YES) undo_go(1); else undo_end(-ECANCELED, "Nothing was changed."); }
static void undo_yes(int how, void *arg)
{
    (void)arg;
    if (how != CARD_YES) { undo_end(-ECANCELED, "Nothing was changed."); return; }
    if (!U.model) { undo_go(0); return; }
    char what[500];
    ksnprintf(what, sizeof what, "Among what goes back is %s. Putting it back ends the model if it runs on this computer on the graphics card. Say no, and nothing at all is changed.", U.names);
    struct kcard k = { .title = "This ends the running model", .what = what, .exact = U.names, .yes = "End the model and undo all", .no = "No, change nothing", .strong = 1, .done = undo_model_yes };
    if (card_open(&k)) undo_end(-EAGAIN, "The question could not be shown. Try again in a moment.");
}
static void undo_back_yes(int how, void *arg);
static void undo_ask(struct req *r)
{
    struct sb o = { 0 };
    char *av[] = { (char *)"/usr/bin/dv-recovery", (char *)"own-back", (char *)"--list", 0 };
    if (U.r || pj.pid || F.o || building) { if (r) req_end(r, -EBUSY, 0, "Wait until what goes on with DeviOS is done."); return; }
    if (T.g) { if (r) req_end(r, -EBUSY, 0, "A change is being tried now. Say first whether it should stay."); else say("A change is being tried now. Say first whether it should stay."); return; }
    U.r = r;
    int rc = job_quick(av, &o, 30000);
    const char *t = o.p ? o.p : "";
    if (rc || !o.n) { undo_end(-EIO, "dv-recovery could not list DeviBuilder's changes. Recovery's screen has the same entry."); sb_free(&o); return; }
    if (!strncmp(t, "There is nothing to undo", 24)) {
        if (strstr(t, "can be taken back")) {
            struct kcard k = { .title = "There is nothing to undo", .what = "DeviOS has no changes of DeviBuilder's. The last undo can be taken back: what it put back goes in again, as a change you are asked to keep.",
                               .exact = t, .yes = "Take the undo back", .no = "Leave it", .done = undo_back_yes };
            if (U.r) { req_end(U.r, 0, 0, "There is nothing to undo: DeviOS has no changes of DeviBuilder's."); U.r = 0; }
            card_open(&k);
        } else undo_end(0, "There is nothing to undo: DeviOS has no changes of DeviBuilder's.");
        sb_free(&o);
        return;
    }
    const char *sum = strstr(t, "\nsummary ");
    U.model = sum && strstr(sum, " model=1");
    U.restart = sum && strstr(sum, " restart=1");
    const char *mn = strstr(t, "(this ends"), *m1 = strstr(t, "if it runs here (");
    U.names[0] = 0;
    if (m1) { m1 += 17; const char *m2 = strstr(m1, " is among"); if (m2) ksnprintf(U.names, sizeof U.names, "%.*s", (int)KMIN(m2 - m1, 190L), m1); }
    (void)mn;
    sb_free(&U.list);
    const char *body = strstr(t, "\n\n");                    /* past the title line, before the summary */
    body = body ? body + 2 : t;
    sb_put(&U.list, body, sum ? (int)(sum - body + 1) : -1);
    struct kcard k = { .title = UNDO_TITLE, .strong = 1,
                       .what = "Everything listed goes back to DeviOS's own: programs, add-ons, the kernel and the settings files these changes wrote. "
                               "Apps you made with DeviBuilder are not part of DeviOS: they stay. A copy is kept, so this undo can be taken back. DeviOS does not restart by itself.",
                       .exact = U.list.p ? U.list.p : "", .yes = "Undo all of it", .no = "No, change nothing", .done = undo_yes };
    if (card_open(&k)) undo_end(-EAGAIN, "The question could not be shown. Try again in a moment.");
    sb_free(&o);
}
void os_undo_all(void) { undo_ask(0); }

/* taking the undo back: the settings and DeviBuilder's window as the undo found them, then the set as a change on trial ("Keep it?") */
static void undo_back_yes(int how, void *arg)
{
    (void)arg;
    if (how != CARD_YES) return;
    char why[300] = "", p[200], q[200];
    struct own *r = kzalloc(sizeof *r), *o = kzalloc(sizeof *o);
    const char *keep = own_record;
    int rc = r && o ? 0 : -ENOMEM;
    struct vfs_stat st;
    if (pj.pid || F.o || T.g) { say("Wait until what goes on with DeviOS is done."); kmfree(r); kmfree(o); return; }
    if (!rc && vfs_lstat(OWN_UNDONE "/when", &st)) { rc = -ENOENT; strlcpy(why, "there is no undo to take back", sizeof why); }
    if (!rc) { own_record = OWN_UNDONE "/record"; rc = own_read(r, why, sizeof why); own_record = keep; }
    if (!rc) rc = own_read(o, why, sizeof why);
    if (!rc && (o->now || o->trial)) { rc = -EBUSY; strlcpy(why, "changes of DeviOS are in now: undo those first", sizeof why); }
    if (rc) { show_text(UNDO_TITLE, why[0] ? why : kstrerror(-rc)); kmfree(r); kmfree(o); return; }
    int c = own_conf_redo(OWN_UNDONE, 0, why, sizeof why), win = 0;
    if (c < 0) klog(KLOG_ERR, TAG ": the undo taken back: settings: %s", why);
    if (!vfs_lstat(OWN_UNDONE "/which", &st)) win = !own_copy_tree(OWN_UNDONE "/which", KP_WHICH);
    struct own_set *s = own_set_of(r, r->now ? r->now : r->trial);
    klog(KLOG_NOTICE, TAG ": the undo is taken back: %d settings files, window %d, set %d", KMAX(c, 0), win, s ? s->id : 0);
    hist_own(c < 0 ? "failed" : "done", "Take the undo of DeviBuilder's changes back", s ? "the parts go in again as a change on trial" : "settings files and DeviBuilder's window");
    if (!s || !s->nfile) {
        show_text(UNDO_TITLE, c < 0 ? why : "The undo is taken back: the settings files and DeviBuilder's window are as DeviBuilder's changes left them.");
        kmfree(r); kmfree(o);
        return;
    }
    int g = s->id;
    while (own_set_of(o, g)) g++;
    ksnprintf(p, sizeof p, OWN_UNDONE "/sets/%d", s->id);
    ksnprintf(q, sizeof q, OWN_SETS "/%d", g);
    own_rm_tree(q);
    if ((rc = own_copy_tree(p, q))) { show_text(UNDO_TITLE, "The kept parts could not be copied back. Is the drive full?"); kmfree(r); kmfree(o); return; }
    for (int i = 0; i < s->nwith; i++) {
        struct own_change *ch = own_change_of(r, s->with[i]);
        if (ch && !own_change_of(o, ch->id) && o->nchange < OWN_MAXCHANGE) { o->change[o->nchange] = *ch; o->change[o->nchange++].state = OWN_TAKEN_BACK; }
    }
    memset(&F, 0, sizeof F);
    F.o = o;
    F.s = *s;
    F.s.id = g;
    F.has_window = win;
    strlcpy(F.title, "Take the undo of DeviBuilder's changes back", sizeof F.title);
    kmfree(r);
    if (own_do(1, put_over)) { offer_free(0); show_text(UNDO_TITLE, "It could not be started. Try again in a moment."); }
}
void os_undo_back(void)
{
    char when[200] = "";
    void *d = 0;
    size_t n = 0;
    if (vfs_read_all(OWN_UNDONE "/when", &d, &n, 64) || !d) { show_text(UNDO_TITLE, "There is no undo to take back."); return; }
    kmfree(d);
    struct sb o = { 0 };
    char *av[] = { (char *)"/usr/bin/dv-recovery", (char *)"own-back", (char *)"--list", 0 };
    job_quick(av, &o, 30000);
    ksnprintf(when, sizeof when, "%s", o.p && strncmp(o.p, "There is nothing to undo", 24) ? "DeviOS has changes of DeviBuilder's now: undo those first." : "");
    sb_free(&o);
    if (when[0]) { show_text(UNDO_TITLE, when); return; }
    struct kcard k = { .title = "Take the undo back?", .what = "What \"" UNDO_TITLE "\" put back goes in again: the settings files as they were, DeviBuilder's window, and the parts as a change you are asked to keep.",
                       .exact = "From the copy in " OWN_UNDONE, .yes = "Take the undo back", .no = "Leave it", .done = undo_back_yes };
    if (card_open(&k)) say("The question could not be shown. Try again in a moment.");
}

int os_ask(struct req *r, struct kp_r *f)
{
    char t[200], n[16];
    int id;
    uint32_t l;
    if (r->type < W_OFFER || r->type > W_SEARCH) return 0;
    if (r->type == W_SEARCH && strcmp(r->proj, KP_DEVIOS)) { req_end(r, -ENOSYS, 0, "An app's files are few: read them."); return 1; }
    if (!os_there()) { req_end(r, -ENOENT, 0, "DeviOS's source is not on this computer: install the package \"src\" in Software."); return 1; }
    strlcpy(r->proj, KP_DEVIOS, sizeof r->proj);
    switch (r->type) {
    case W_OFFER: {
        id = number(f, 100000000);
        const char *s = kp_gt(f, 8 * KP_KB, 0);
        if (f->bad) req_end(r, -EPERM, 0, "That is no offer.");
        else offer_start(r, id, s, 0);
        return 1; }
    case W_PARTS: {
        const char *why;
        strlcpy(t, kp_gt(f, 199, 0), sizeof t);
        if (f->bad || (*t && !os_file(t, &why))) req_end(r, -EINVAL, 0, "That is no file of DeviOS's source.");
        else src_job(r, "parts", *t ? t : 0, 0, 0, 0, 120000, parts_end);
        return 1; }
    case W_CHANGE:
        id = number(f, 100000000);
        strlcpy(t, kp_gt(f, 199, 0), sizeof t);
        if (f->bad || (!id && (!name_plain(t, 79) || strchr(t, '"')))) { req_end(r, -EINVAL, 0, "A change needs a short name, like Taller taskbar, without quotes."); return 1; }
        r->n = id;
        strlcpy(r->s, t, sizeof r->s);
        aside_go(r);
        return 1;
    case W_CHANGES: src_job(r, "changes", 0, 0, 0, 0, 60000, changes_end); return 1;
    case W_BRING:
        if (building) { req_end(r, -EBUSY, 0, "DeviOS's parts are being built still."); return 1; }
        r->n = 0;
        aside_go(r);
        return 1;
    case W_BACK:
        id = number(f, 100000000);
        if (building || F.o || pj.pid) { req_end(r, -EBUSY, 0, "Wait until what goes on with DeviOS is done."); return 1; }
        if (T.g) { req_end(r, -EBUSY, 0, "A change is being tried now. Say first whether it should stay."); return 1; }
        if (!id) { undo_ask(r); return 1; }
        r->n = id;
        aside_go(r);
        return 1;
    case W_SEARCH: {
        static const char *const kind[] = { "", "text", "name", "defined", "used", "diff" };
        char below[200];
        const char *why;
        id = (int)kp_gu(f);
        strlcpy(t, kp_gt(f, 120, 0), sizeof t);
        strlcpy(below, kp_gt(f, 160, 0), sizeof below);
        l = (uint32_t)KMAX(number(f, 400), 1);
        size_t bl = strlen(below);
        while (bl && below[bl - 1] == '/') below[--bl] = 0;
        if (!f->bad && id == KG_DIFF && *t && strlen(t) < 6 && strspn_digits(t) == strlen(t)) { src_job(r, "diff", t, 0, 0, 0, 60000, search_end); return 1; }
        if (f->bad || id < KG_TEXT || id > KG_USED || !name_plain(t, 120) || (*below && !os_file(below, &why) && strncmp(why, "That name is a folder", 21))) { req_end(r, -EINVAL, 0, "One word or a piece of a line, and a folder like user/shell or none."); return 1; }
        ksnprintf(n, sizeof n, "%d", (int)l);
        src_job(r, "find", kind[id], t, below, n, 120000, search_end);
        return 1; }
    }
    return 0;
}

/* ------------------------------------------------------------ for the owner: the list, the switch */
void os_list(void)
{
    static const char *const word[] = { "", "not in yet", "is being tried", "waits for your answer", "in", "given up", "taken back", "waits for the newer DeviOS" };
    struct own *o = kzalloc(sizeof *o);
    struct sb t = { 0 };
    char w[300];
    int e = o ? own_read(o, w, sizeof w) : -ENOMEM;
    if (e) sb_put(&t, o ? w : "There is no memory.", -1);
    else {
        for (int i = o->nchange - 1; i >= 0; i--) sb_fmt(&t, "%s: %s (made on Build %d)\n", o->change[i].name, word[KCLAMP(o->change[i].state, 0, OWN_NSTATE - 1)], o->change[i].build);
        const struct own_set *s = own_set_of(o, o->now);
        if (s) sb_put(&t, "\nParts of DeviOS that are your own now:\n", -1);
        for (int i = 0; s && i < s->nfile; i++) sb_fmt(&t, "  %s\n", s->file[i].kind == OWN_CORE ? "the kernel's core" : s->file[i].path);
    }
    show_text("Your changes of DeviOS", t.n ? t.p : "None. DeviOS is as it came.");
    sb_free(&t);
    kmfree(o);
}

static int switch_put(const char *path, int on)              /* called from a click in a window of ours, and for "off" */
{
    char t[100];
    vfs_mkdir_p(OWN_DIR, 0700);
    if (!on) { int e = dv_unlink(path); return e == -ENOENT ? 0 : e; }
    ksnprintf(t, sizeof t, "%s.new", path);
    int fd = dv_open(t, DV_O_WRONLY | DV_O_CREAT | DV_O_TRUNC | DV_O_CLOEXEC | O_NOFOLLOW, 0600);
    int e = fd < 0 ? fd : dv_write(fd, "1\n", 2) == 2 ? 0 : -EIO;
    if (fd >= 0) { dv_syscall(74, fd, 0, 0, 0, 0, 0); dv_close(fd); }
    return e ? e : dv_rename(t, path);
}
static void news(int n) { struct kp_w w = { 0 }; if (V.pid && V.up) { kp_u(&w, (uint32_t)n); kp_send(&K, K_NEWS, 0, &w); } }

static void switched(int how, void *arg)
{
    int on = arg != 0;                                       /* what it becomes */
    if (how != CARD_YES) return;
    int e = switch_put(OWN_PROTECT, on);
    hist_own(e ? "failed" : "done", on ? "DeviBuilder may change the parts that protect this computer" : "DeviBuilder may not change the parts that protect this computer", OWN_PROTECT);
    klog(KLOG_WARN, TAG ": the switch for the parts that protect this computer is %s%s", on ? "on" : "off", e ? " (it could not be written)" : "");
    news(os_protects() ? 2 : 3);
}
void os_switch(void)
{
    int on = os_protects();
    struct kcard off = { .title = "DeviBuilder may change these parts now", .what = "You allowed DeviBuilder to change the parts that protect you and this computer. Turn it off again when you are done with that. What was changed already stays as it is.",
                         .exact = "", .yes = "Turn it off", .no = "Leave it on", .strong = 1, .done = switched, .arg = 0 };
    struct kcard k = { .title = "DeviBuilder may change the parts that protect this computer", .strong = 2,
                       .what = "Off is right unless you know why you need it. These parts ask you before anything is done, keep the fence around apps, check what is genuine, and bring DeviOS back when a change breaks it. "
                               "When it is on, DeviBuilder still asks you for every single change, with a card like this one.",
                       .exact = "dv-builder's own part that asks (the keeper), the list of what is never done, the fence, the check of signatures, updates, live patches, Recovery and the way back.\n\n"
                                "With a mistake in them nothing may stop a program from reading your files or erasing them, and Recovery may not work.\nWith a changed keeper no add-on and no core of your own can be put in any more.",
                       .yes = "Turn it on", .no = "Leave it off", .done = switched, .arg = &T.g };
    if (card_open(on ? &off : &k)) klog(KLOG_WARN, TAG ": the switch could not be shown");
}

/* ------------------------------------------------------------ Full mode: nothing asks any more (docs/keeper.md).  full_set(1) is reached from full_yes() only,
 * and that from a click on our own card (kp_card.c, press) */
static void full_set(int on)
{
    if (!on) hist_own("done", "Full mode is turned off", "DeviBuilder asks again");
    int e = switch_put(OWN_FULL, on);
    if (on || e) hist_own(e ? "failed" : "done", on ? "Full mode is turned on" : "Turn Full mode off", OWN_FULL);
    klog(KLOG_WARN, TAG ": Full mode is %s%s", os_full() ? "on" : "off", e ? " (it could not be written)" : "");
    act_full = os_full();
    news(os_full() ? 4 : 5);
    news(os_protects() ? 2 : 3);
    if (os_full()) return;
    if (e) say("Full mode could not be turned off: %s. Try again, or restart the computer.", kstrerror(-e));
    if (T.g && T.asked && T.full && !T.answered) T.asked = T.full = 0;        /* what is on trial now: the owner is asked after all */
    ver_asks();
}
static void full_yes(int how, void *arg) { if (how == CARD_YES) full_set(arg != 0); }
void os_full_off(void) { if (os_full()) full_set(0); }

void os_full_switch(void)
{
    struct kcard off = { .title = "Full mode is on", .what = "DeviBuilder does everything without asking you. Turn it off, and it asks again before it does something. What was done already stays as it is.",
                         .exact = "", .yes = "Turn it off", .no = "Leave it on", .strong = 1, .done = full_yes, .arg = 0 };
    struct kcard on = { .title = "Turn Full mode on?", .strong = 2, .band = "Nothing asks you any more",
                        .what = "DeviBuilder then changes DeviOS, the kernel too, runs commands as the system's administrator, and removes or overwrites files, all without asking you. "
                                "A mistake of the model, or something it reads on the web, can do harm, and not all of it can be undone.\n"
                                "It is meant to leave three things alone: erasing or formatting drives, the keys for updates, and your saved passwords and sign-ins. But that is no wall: a command could still do it.",
                        .exact = "A change of DeviOS that breaks is still taken back by itself.\nRecovery still has \"Start without my own changes\".\n\"What DeviBuilder did\" lists everything that was done.",
                        .undo = "One click turns it off again, in DeviBuilder or in Settings. What was done until then stays.", .yes = "Turn Full mode on", .no = "Leave it off", .done = full_yes, .arg = &T };
    if (card_open(os_full() ? &off : &on)) klog(KLOG_WARN, TAG ": the switch could not be shown");
}

/* ------------------------------------------------------------ "Run DeviBuilder outside the fence" (docs/keeper.md).  Off: the window starts behind the fence, as
 * always.  On: kp_main.c starts it as an ordinary program.  Like the other switches only a click on this card turns it on: Settings and the window
 * can only open the card (`dv-builder --fence`, W_SHOW KS_FENCE), and the model has no tool for it.  It counts from the window's next start. */
static void fenced_yes(int how, void *arg)
{
    int on = arg != 0;
    if (how != CARD_YES) return;
    int e = switch_put(OWN_UNFENCED, on);
    hist_own(e ? "failed" : "done", on ? "DeviBuilder runs outside the fence" : "DeviBuilder runs behind the fence again", OWN_UNFENCED);
    klog(KLOG_WARN, TAG ": DeviBuilder's window starts %s the fence from its next start%s", os_unfenced() ? "outside" : "behind", e ? " (it could not be written)" : "");
    news(os_unfenced() ? 6 : 7);
    if (e) say("The setting could not be written: %s.", kstrerror(-e));
    else if (V.pid && V.up) fence_ask_at = clock_ms() + 400;
}
static void fence_restart_yes(int how, void *arg) { (void)arg; if (how == CARD_YES && V.pid) window_end("it starts again for the fence setting"); }
static void fence_tick(void)
{
    if (!fence_ask_at || clock_ms() < fence_ask_at || card_up(0)) return;
    fence_ask_at = 0;
    struct kcard k = { .title = "Restart DeviBuilder now?", .what = "The new setting counts from DeviBuilder's next start. Your talks and projects stay as they are.",
                       .exact = "", .yes = "Restart now", .no = "Later", .done = fence_restart_yes, .arg = 0 };
    if (card_open(&k)) klog(KLOG_WARN, TAG ": the question to restart could not be shown");
}
void os_fence_switch(void)
{
    struct kcard off = { .title = "DeviBuilder runs outside the fence", .what = "DeviBuilder's window runs like any other program. Turn this off, and from its next start it runs behind the fence again: "
                                 "then it can do nothing to this computer by itself, and asks for everything.", .exact = "", .yes = "Put the fence back", .no = "Leave it outside", .done = fenced_yes, .arg = 0 };
    struct kcard on = { .title = "Run DeviBuilder outside the fence?", .strong = 1,
                        .what = "Off is right for most people. Today DeviBuilder's window runs behind a fence: it can do nothing to this computer by itself, and everything that needs a right goes through the part of it that asks you.\n"
                                "Outside the fence it is an ordinary program: it can use the network, read and write your files, and use the graphics card like any app, and nothing stands between it and the system.",
                        .exact = "What changes DeviOS or the computer still asks you on a card, unless Full mode is on.\nApps that DeviBuilder makes still run behind their own fence, unless you let one out.\nIt counts from DeviBuilder's next start.",
                        .undo = "One click puts the fence back, here or in Settings, DeviBuilder.", .yes = "Run it outside", .no = "Leave the fence", .done = fenced_yes, .arg = &fence_ask_at };
    if (card_open(os_unfenced() ? &off : &on)) klog(KLOG_WARN, TAG ": the switch could not be shown");
}
