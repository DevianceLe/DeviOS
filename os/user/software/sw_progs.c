/* sw_progs.c -- the programs that the owner added from Alpine's catalog: what is asked for, one after the
 * other; the daily look for newer versions; the notice (sw_upd.h, sw_progs.h).
 *
 * The window and the commands only write down what is wanted (P_QUEUE, a file a program).  The daemon has a small thread
 * that starts `dv-software apk --worker` when there is something to do: a process of its own, so that a big program
 * never stands in the way of an update of DeviOS, and its end, however it comes, is only its own.  The worker does the
 * entries in the order they were made, says how far it is in P_RUN/now, and ends.  An entry goes when its work is done:
 * after a power cut the worker begins with it again (a change that was cut off is finished first, apk_put.c).
 *
 *   P_QUEUE/<name>   "add|del|up\n<number>\n"; the names @catalog (fetch the catalog) and @look (the daily look) too
 *   P_NEW            "looked=<time>", "bytes=", "libs=", then "<name>\t<human>\t<from>\t<to>\t<bytes>": what is newer
 *   P_TOLD           "<name> <version>": the notice came already
 *   P_AUTO           "1": newer versions are installed by themselves
 *   P_SOON           an update of DeviOS took something away that a program here needs: the next look is due now
 *   P_RUN (in memory, new after each start)  now: name, op, phase, done, total;  done-<name>: op, 0 or -errno, time, why;
 *                    cancel-<name>;  tried: the last daily look that was begun;  seen: the page is on the screen
 *
 * Markers: "software: programs worker starts|ends", "software: programs <op> <name>: <done|error>",
 * "software: programs look: <n> newer, <n> libraries". */
#include "sw_progs.h"
#include "sw_upd.h"
#include "sw.h"
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "task.h"
#include "proc.h"
#include "vfs.h"
#include "ui.h"
#include "sw_ui.h"
#include "dvsys.h"
#include "update_int.h"

#define P_DIR   "/var/lib/dvpkg/progs"
#define P_QUEUE P_DIR "/queue"
#define P_NEW   P_DIR "/new"
#define P_TOLD  P_DIR "/told"
#define P_AUTO  P_DIR "/auto"
#define P_SOON  P_DIR "/soon"
#define P_RUN   "/tmp/.dv-programs"
#define P_WORLD "/etc/apk/world"
#define DAY 86400

/* ------------------------------------------------------------ small files */
static int put(const char *path, const char *d, size_t n)     /* whole or not at all */
{
    char t[300];
    ksnprintf(t, sizeof t, "%s.%d.tmp", path, dv_getpid());
    int rc = vfs_write_all(t, d, n);
    if (rc == -ENOENT) {                                      /* its folder is not there yet */
        char dir[300];
        strlcpy(dir, path, sizeof dir);
        char *s = strrchr(dir, '/');
        if (s) { *s = 0; vfs_mkdir_p(dir, 0755); }
        rc = vfs_write_all(t, d, n);
    }
    if (!rc) rc = vfs_rename(t, path);
    if (rc) vfs_unlink(t);
    return rc;
}

static char *get(const char *path)                             /* its text, or 0; kmfree it */
{
    void *d = 0;
    size_t n = 0;
    return vfs_read_all(path, &d, &n, 1u << 20) ? 0 : d;
}

/* the next field of a text, cut off at sep */
static char *field(char **s, char sep)
{
    char *a = *s, *e = a ? strchr(a, sep) : 0;
    if (!a) return (char *)"";
    if (e) *e = 0;
    *s = e ? e + 1 : 0;
    return a;
}

static int name_ok(const char *s)
{
    size_t l = strlen(s);
    if (!l || l > 63 || s[0] == '.' || s[0] == '-') return 0;
    for (; *s; s++) if (*s <= ' ' || *s == '/') return 0;
    return 1;
}

static const char *op_word(int op) { return op == APK_ADD ? "add" : op == APK_DEL ? "del" : op == APK_UP ? "up" : "look"; }
static int op_of(const char *w) { return !strcmp(w, "add") ? APK_ADD : !strcmp(w, "del") ? APK_DEL : !strcmp(w, "up") ? APK_UP : 0; }

/* ------------------------------------------------------------ the queue */
static int ask(int op, const char *name)
{
    char p[200], t[64];
    static uint32_t last;
    uint32_t ms = (uint32_t)(clock_ms() % 1000000);
    if (ms <= last && last - ms < 1000) ms = last + 1;        /* several at one moment keep their order */
    last = ms;
    ksnprintf(p, sizeof p, P_QUEUE "/%s", name);
    ksnprintf(t, sizeof t, "%s\n%lld%06u\n", op_word(op), (long long)clock_time(), ms % 1000000);
    return put(p, t, strlen(t));
}

int sw_progs_ask(int op, const char *name)
{
    char p[200];
    if (!name || !name_ok(name) || name[0] == '@' || (op != APK_ADD && op != APK_DEL && op != APK_UP)) return -EINVAL;
    sw_progs_seen(name);
    ksnprintf(p, sizeof p, P_RUN "/cancel-%s", name);
    vfs_unlink(p);
    klog(KLOG_INFO, "software: programs asked: %s %s", op_word(op), name);
    return ask(op, name);
}

int sw_progs_catalog(void) { sw_progs_seen("@catalog"); return ask(0, "@catalog"); }

void sw_progs_cancel(const char *name)
{
    char p[200];
    if (!name_ok(name)) return;
    ksnprintf(p, sizeof p, P_RUN "/cancel-%s", name);          /* it may just have begun: then this ends it */
    put(p, "1\n", 2);
    ksnprintf(p, sizeof p, P_QUEUE "/%s", name);
    vfs_unlink(p);
}

struct item { char name[64]; int op; uint64_t seq; };
static int queue_read(struct item *v, int max)                 /* in their order */
{
    char *names = 0, p[200];
    int cnt = upd_dir_names(P_QUEUE, &names), n = 0;
    const char *s = names;
    for (int i = 0; i < cnt && n < max; i++, s += strlen(s) + 1) {
        if (!name_ok(s) || strstr(s, ".tmp")) continue;
        ksnprintf(p, sizeof p, P_QUEUE "/%s", s);
        char *t = get(p), *q = t;
        if (!t) continue;
        struct item x;
        strlcpy(x.name, s, sizeof x.name);
        x.op = op_of(field(&q, '\n'));
        x.seq = kstrtoull(field(&q, '\n'), 0, 10);
        kmfree(t);
        if (!x.op && s[0] != '@') continue;
        int k = n++;
        for (; k > 0 && v[k - 1].seq > x.seq; k--) v[k] = v[k - 1];
        v[k] = x;
    }
    kmfree(names);
    return n;
}

/* ------------------------------------------------------------ what runs, for the window */
static struct item cur;                                        /* the worker: what it does now */
static int cur_state, cur_cancel;
static uint64_t said_ms, asked_ms;

static void now_write(int state, uint64_t done, uint64_t total)
{
    char t[200];
    cur_state = state;
    said_ms = clock_ms();
    ksnprintf(t, sizeof t, "%s\n%s\n%d\n%llu\n%llu\n", cur.name, op_word(cur.op), state, (unsigned long long)done, (unsigned long long)total);
    put(P_RUN "/now", t, strlen(t));
}
static void on_progress(int phase, uint64_t done, uint64_t total, const char *name)
{
    int s = phase == APK_PH_LOOK ? SP_LOOKS : phase == APK_PH_FETCH ? SP_FETCHES : phase == APK_PH_UNPACK ? SP_UNPACKS : SP_PUTS;
    (void)name;
    if (s != cur_state || clock_ms() - said_ms >= 200) now_write(s, done, total);
}
static int on_cancel(void)
{
    char p[200];
    struct vfs_stat st;
    uint64_t t = clock_ms();
    if (cur_cancel || t - asked_ms < 150) return cur_cancel;
    asked_ms = t;
    ksnprintf(p, sizeof p, P_RUN "/cancel-%s", cur.name);
    cur_cancel = !vfs_stat(p, &st);
    return cur_cancel;
}

static void ended(int rc, const char *why)
{
    char p[200], t[400];
    ksnprintf(p, sizeof p, P_RUN "/done-%s", cur.name);
    ksnprintf(t, sizeof t, "%s\n%d\n%lld\n%s\n", op_word(cur.op), rc, (long long)clock_time(), why);
    put(p, t, strlen(t));
    vfs_unlink(P_RUN "/now");
}

int sw_progs_runs(struct sw_prog_run *v, int max)
{
    static struct item q[64];
    static volatile int busy;
    char *t, *s, *names = 0, p[200];
    int n = 0, nq, cnt;
    if (__atomic_exchange_n(&busy, 1, __ATOMIC_ACQUIRE)) return 0;
    if ((t = get(P_RUN "/now")) && max > 0) {
        struct sw_prog_run *x = &v[n++];
        s = t;
        memset(x, 0, sizeof *x);
        strlcpy(x->name, field(&s, '\n'), sizeof x->name);
        x->op = op_of(field(&s, '\n'));
        x->state = (int)kstrtol(field(&s, '\n'), 0, 10);
        x->done = kstrtoull(field(&s, '\n'), 0, 10);
        x->total = kstrtoull(field(&s, '\n'), 0, 10);
        if (!strcmp(x->name, "@catalog") || !strcmp(x->name, "@look")) x->name[0] = 0;
    }
    kmfree(t);
    nq = queue_read(q, 64);
    for (int i = 0; i < nq && n < max; i++) {
        const char *nm = q[i].op ? q[i].name : "";
        if (n && !strcmp(v[0].name, nm)) continue;             /* its entry stays until it is done */
        struct sw_prog_run *x = &v[n++];
        memset(x, 0, sizeof *x);
        strlcpy(x->name, nm, sizeof x->name);
        x->op = q[i].op;
        x->state = SP_WAITS;
    }
    int busy_n = n;
    cnt = upd_dir_names(P_RUN, &names);
    s = names;
    for (int i = 0; i < cnt && n < max; i++, s += strlen(s) + 1) {
        if (strncmp(s, "done-", 5) || strstr(s, ".tmp")) continue;
        const char *nm = s[5] == '@' ? "" : s + 5;
        int again = 0;
        for (int k = 0; k < busy_n; k++) again |= !strcmp(v[k].name, nm);
        if (again) continue;
        ksnprintf(p, sizeof p, P_RUN "/%s", s);
        char *d = get(p), *f = d;
        if (!d) continue;
        struct sw_prog_run *x = &v[n++];
        memset(x, 0, sizeof *x);
        strlcpy(x->name, nm, sizeof x->name);
        x->op = op_of(field(&f, '\n'));
        x->state = kstrtol(field(&f, '\n'), 0, 10) ? SP_FAILED : SP_DONE;
        x->when = kstrtoll(field(&f, '\n'), 0, 10);
        strlcpy(x->text, field(&f, '\n'), sizeof x->text);
        kmfree(d);
    }
    kmfree(names);
    __atomic_store_n(&busy, 0, __ATOMIC_RELEASE);
    return n;
}

void sw_progs_seen(const char *name)
{
    char p[200];
    ksnprintf(p, sizeof p, P_RUN "/done-%s", name[0] ? name : "@catalog");
    vfs_unlink(p);
}

void sw_progs_watch(void)
{
    static uint64_t t;
    if (t && clock_ms() - t < 1500) return;
    t = clock_ms();
    put(P_RUN "/seen", "1\n", 2);
}
static int watched(void)
{
    struct vfs_stat st;
    return !vfs_stat(P_RUN "/seen", &st) && clock_time() - (int64_t)st.mtime < 8;
}

/* ------------------------------------------------------------ names */
void sw_progs_human(const char *pkg, char *out, size_t cap)
{
    const char *h = 0, *l = 0;
    char f[300];
    if (sw_name_known(pkg, &h, &l, 0) && h) { strlcpy(out, h, cap); return; }
    if (apk_file_of(pkg, "/usr/share/applications/", ".desktop", f, sizeof f)) {
        char *t = get(f), *n = t ? strstr(t, "\nName=") : 0;
        if (n) {
            char *s = n + 6;
            strlcpy(out, field(&s, '\n'), cap);
            kmfree(t);
            if (out[0]) return;
        } else kmfree(t);
    }
    strlcpy(out, pkg, cap);                                    /* a command, a library: as it is typed */
}

/* ------------------------------------------------------------ what is newer */
int sw_progs_new(struct sw_prog_new *v, int max, uint64_t *bytes, int *libs)
{
    char *t = get(P_NEW), *s = t;
    int n = 0;
    if (bytes) *bytes = 0;
    if (libs) *libs = 0;
    while (s && *s) {
        char *l = field(&s, '\n');
        if (!strncmp(l, "bytes=", 6)) { if (bytes) *bytes = kstrtoull(l + 6, 0, 10); }
        else if (!strncmp(l, "libs=", 5)) { if (libs) *libs = (int)kstrtol(l + 5, 0, 10); }
        else if (strchr(l, '\t')) {
            if (n < max && v) {
                struct sw_prog_new *x = &v[n];
                memset(x, 0, sizeof *x);
                strlcpy(x->name, field(&l, '\t'), sizeof x->name);
                strlcpy(x->human, field(&l, '\t'), sizeof x->human);
                strlcpy(x->from, field(&l, '\t'), sizeof x->from);
                strlcpy(x->to, field(&l, '\t'), sizeof x->to);
                x->bytes = kstrtoull(field(&l, '\t'), 0, 10);
            }
            n++;
        }
    }
    kmfree(t);
    return n;
}

int64_t sw_progs_checked(void)
{
    char *t = get(P_NEW);
    int64_t at = t && !strncmp(t, "looked=", 7) ? kstrtoll(t + 7, 0, 10) : 0;
    kmfree(t);
    return at;
}

/* from the catalog that is here and what is installed; looked: the catalog was fetched just now */
static int news_write(int looked)
{
    static struct apk_new v[64];
    uint64_t all = 0;
    int libs = 0, n = apk_news(v, 64, &all, &libs);
    size_t cap = 64 * 300 + 200, o = 0;
    char *b, h[64];
    if (n < 0) { if (!looked) return n; n = 0; }
    if (!(b = kmalloc(cap))) return -ENOMEM;
    o += (size_t)ksnprintf(b, cap, "looked=%lld\nbytes=%llu\nlibs=%d\n", (long long)(looked ? clock_time() : sw_progs_checked()), (unsigned long long)all, libs);
    for (int i = 0; i < n && i < 64; i++) {
        sw_progs_human(v[i].name, h, sizeof h);
        o += (size_t)ksnprintf(b + o, cap - o, "%s\t%s\t%s\t%s\t%llu\n", v[i].name, h, v[i].from, v[i].to, (unsigned long long)v[i].bytes);
    }
    put(P_NEW, b, o);
    kmfree(b);
    klog(KLOG_NOTICE, "software: programs look: %d newer, %d libraries", n, libs);
    return n;
}
void sw_progs_news(void) { struct vfs_stat st; if (!vfs_stat(P_NEW, &st)) news_write(0); }

int sw_progs_update(const char *name)
{
    static struct sw_prog_new v[64];
    int libs = 0, n, rc = 0;
    if (name) return sw_progs_ask(APK_UP, name);
    n = sw_progs_new(v, 64, 0, &libs);
    for (int i = 0; i < n && i < 64 && !rc; i++) rc = sw_progs_ask(APK_UP, v[i].name);
    if (!rc && libs) rc = ask(APK_UP, "@libs");                /* what only supports them, last: most of it came with them */
    return !n && !libs ? -ENOENT : rc;
}

int sw_progs_auto(void)
{
    char *t = get(P_AUTO);
    int on = t && t[0] == '1';
    kmfree(t);
    return on;
}
int sw_progs_auto_set(int on) { return put(P_AUTO, on ? "1\n" : "0\n", 2); }

/* ------------------------------------------------------------ the notice */
static void list_names(char *out, size_t cap, struct sw_prog_new *const *v, int n)      /* "GIMP, Krita and Inkscape" */
{
    out[0] = 0;
    for (int i = 0; i < n && i < 4; i++) {
        size_t l = strlen(out);
        int last = i == n - 1 || i == 3;
        if (i == 3 && n > 4) { ksnprintf(out + l, cap - l, " and %d more", n - 3); break; }
        ksnprintf(out + l, cap - l, "%s%s", i ? (last ? " and " : ", ") : "", v[i]->human);
    }
}

/* once for each new version; a program that was only built anew (3.2.4-r3) is in the list, but nobody is told */
static void notice(void)
{
    static struct sw_prog_new v[64];
    struct sw_prog_new *fresh[64];
    uint64_t all = 0;
    int n = sw_progs_new(v, 64, &all, 0), k = 0;
    char *told = get(P_TOLD), line[128], names[200], title[128], text[320], mb[24], *b;
    size_t o = 0, cap = 64 * 130;
    if (n > 64) n = 64;
    if (!(b = kmalloc(cap))) { kmfree(told); return; }
    for (int i = 0; i < n; i++) {
        ksnprintf(line, sizeof line, "%s %s\n", v[i].name, v[i].to);
        const char *at = told ? strstr(told, line) : 0;
        if ((!at || (at != told && at[-1] != '\n')) && !strstr(v[i].to, "-r")) fresh[k++] = &v[i];
        o += (size_t)ksnprintf(b + o, cap - o, "%s", line);
    }
    put(P_TOLD, b, o);
    kmfree(b);
    kmfree(told);
    if (!k) return;
    sw_size(k == 1 && n == 1 ? fresh[0]->bytes : all, mb, sizeof mb);        /* as the pages write it */
    if (k == 1) {
        ksnprintf(title, sizeof title, "%s %s is ready", fresh[0]->human, fresh[0]->to);
        ksnprintf(text, sizeof text, n == 1 ? "You have %s. Software has the new version (%s) when you want it." : "You have %s. Software has the new version when you want it.", fresh[0]->from, mb);
    } else {
        ksnprintf(title, sizeof title, "%d programs have a newer version", k);
        list_names(names, sizeof names, fresh, k);
        ksnprintf(text, sizeof text, "%s. Software has them when you want them (%s in all).", names, mb);
    }
    klog(KLOG_NOTICE, "software: programs notice: %d newer", k);
    sw_notify(title, text, UI_ICON_INSTALLER);
}

/* ------------------------------------------------------------ the worker */
/* newer versions by themselves, when the owner wants that: not of a program that is open, and never in anybody's way */
static void auto_update(void)
{
    static struct sw_prog_new v[64], got[64];
    struct sw_prog_new *gp[64];
    int libs = 0, n = sw_progs_new(v, 64, 0, &libs), k = 0, open = 0;
    char title[128], text[320], names[200];
    apk_polite = 1;
    for (int i = 0; i < n && i < 64 && !cur_cancel; i++) {
        if (apk_runs(v[i].name)) { open++; klog(KLOG_INFO, "software: programs auto: %s is open; the next time", v[i].name); continue; }
        int rc = apk_op(APK_UP, v[i].name);
        klog(rc ? KLOG_WARN : KLOG_NOTICE, "software: programs auto up %s: %s", v[i].name, rc ? kstrerror(rc) : "done");
        if (!rc) { got[k] = v[i]; gp[k] = &got[k]; k++; }
    }
    if (libs && !open && !cur_cancel) apk_op(APK_UP, 0);
    apk_polite = 0;
    news_write(0);
    if (!k) return;
    if (k == 1) {
        if (strstr(got[0].to, "-r")) ksnprintf(title, sizeof title, "%s was updated", got[0].human);     /* the same version, built anew */
        else ksnprintf(title, sizeof title, "%s is now %s", got[0].human, got[0].to);
        ksnprintf(text, sizeof text, "DeviOS installed the newer version, as you wanted.");
    } else {
        ksnprintf(title, sizeof title, "%d programs were updated", k);
        list_names(names, sizeof names, gp, k);
        ksnprintf(text, sizeof text, "%s.", names);
    }
    sw_notify(title, text, UI_ICON_INSTALLER);
}

static void do_item(void)
{
    char p[200], why[240] = "", human[64], title[128];
    struct vfs_stat st;
    int rc, all = !strcmp(cur.name, "@libs");
    cur_cancel = 0;
    asked_ms = 0;
    now_write(SP_LOOKS, 0, 0);
    ksnprintf(p, sizeof p, P_QUEUE "/%s", cur.name);
    if (vfs_stat(p, &st)) { vfs_unlink(P_RUN "/now"); return; }        /* it was taken back this moment */
    klog(KLOG_NOTICE, "software: programs %s %s", op_word(cur.op), cur.name);
    if (!cur.op) {
        rc = apk_cat_fetch();
        if (!strcmp(cur.name, "@look")) {
            if (!rc) {
                vfs_unlink(P_SOON);
                news_write(1);
                if (sw_progs_auto()) auto_update();
                notice();                                      /* what is still to be done by hand */
            }
        } else if (!rc) sw_progs_news();
    } else {
        rc = apk_op(cur.op, all ? 0 : cur.name);
        if (!rc) news_write(0);
    }
    if (rc) apk_op_words(why, sizeof why);
    klog(rc ? KLOG_WARN : KLOG_NOTICE, "software: programs %s %s: %s", op_word(cur.op), cur.name, rc ? kstrerror(rc) : "done");
    vfs_unlink(p);
    ksnprintf(p, sizeof p, P_RUN "/cancel-%s", cur.name);
    vfs_unlink(p);
    if (rc == -ECANCELED || !strcmp(cur.name, "@look") || all) { vfs_unlink(P_RUN "/now"); return; }
    ended(rc, why);
    if (!cur.op || watched()) return;
    sw_progs_human(cur.name, human, sizeof human);
    ksnprintf(title, sizeof title, rc ? "%s: it did not work" : cur.op == APK_ADD ? "%s is installed" : cur.op == APK_UP ? "%s is up to date" : "%s is removed", human);
    int start = apk_file_of(cur.name, "/usr/share/applications/", ".desktop", p, sizeof p);
    sw_notify(title, rc ? why : cur.op == APK_ADD ? (start ? "You find it in Start." : "Software says how to start it.") : cur.op == APK_UP ? "The new version starts the next time you open it." : "Your own files are still there.",
              rc ? UI_ICON_WARNING : UI_ICON_INSTALLER);
}

/* DeviOS was updated: what the programs here used of it and is gone comes from the catalog.  When that has something else
 * now, their newer versions are needed: the look for them does not wait for tomorrow */
static int rebase(void)
{
    int miss = 0, rc;
    apk_polite = 1;
    rc = apk_rebase(&miss);
    apk_polite = 0;
    klog(rc ? KLOG_WARN : KLOG_NOTICE, "software: programs and DeviOS's new files: %s, %d missing", rc ? kstrerror(rc) : "done", miss);
    if (rc == -EFBIG) {
        char mb[24];
        uint64_t all = 0;
        news_write(0);
        sw_progs_new(0, 0, &all, 0);
        sw_size(all, mb, sizeof mb);
        char t[200];
        ksnprintf(t, sizeof t, "Software can download them when you want: Programs, Update (%s).", mb);
        sw_notify("Your programs need other libraries", t, UI_ICON_INSTALLER);
        rc = 0;
    }
    if (rc) return rc;
    sw_progs_news();
    if (miss) { put(P_SOON, "1\n", 2); vfs_unlink(P_RUN "/tried"); }
    return 0;
}

/* what nobody asked for by hand, once nothing else waits */
static int look_after(void)
{
    int rc = 0;
    memset(&cur, 0, sizeof cur);
    strlcpy(cur.name, "@fix", sizeof cur.name);
    cur_cancel = 0;
    if (apk_base_new()) rc = rebase();
    if (!rc && apk_wanted()) {
        rc = apk_op(APK_FIX, 0);
        klog(rc ? KLOG_WARN : KLOG_NOTICE, "apk: what DeviOS's own programs need: %s", rc ? kstrerror(rc) : "there");
    }
    vfs_unlink(P_RUN "/now");
    return rc;
}

/* 0: nothing is left to do; else the daemon waits a while before it starts the next one */
int sw_progs_worker(void)
{
    static struct item q[64];
    int rc = 0, looked = 0;
    if (apk_enter()) return 3;                                 /* a command is at it */
    klog(KLOG_INFO, "software: programs worker starts");
    apk_on_progress = on_progress;
    apk_on_cancel = on_cancel;
    memset(&cur, 0, sizeof cur);
    vfs_unlink(P_RUN "/now");                                  /* of one that was cut off */
    if ((rc = apk_recover())) klog(KLOG_WARN, "software: programs: a change that was cut off can't be finished yet (%s)", kstrerror(rc));
    for (int still = 0; !apk_unfinished() && still < 12; still++) {     /* a moment longer: often one more comes */
        if (queue_read(q, 64) > 0) {
            cur = q[0];
            do_item();
            still = 0;
        } else if (!looked) {
            looked = 1;
            rc = look_after();
            still = 0;
        } else task_sleep_ms(250);
    }
    vfs_unlink(P_RUN "/now");
    apk_leave();
    klog(KLOG_INFO, "software: programs worker ends");
    return rc ? 1 : 0;
}

/* ------------------------------------------------------------ the daemon's thread */
/* the daily look: only for an owner who added programs, with automatic updates on and not paused, when the network is
 * there and nobody else uses it.  It only puts "@look" into the queue: call it as often as you like */
void sw_progs_daily(void)
{
    static uint64_t next, rx, rx_ms;
    static int quiet, was_soon;
    uint64_t t = clock_ms(), r;
    int64_t now = clock_time(), last;
    struct vfs_stat st;
    struct dvupd_info in;
    int soon = !vfs_stat(P_SOON, &st);
    if (t < next && soon == was_soon) return;
    was_soon = soon;
    next = t + 1000;
    if (vfs_stat(P_WORLD, &st) || !st.size || !upd_sp()->auto_on || !upd_installed()) { next = t + 60000; return; }
    last = sw_progs_checked();
    if (last > now || soon) last = 0;                          /* the clock was wrong then; or it can't wait */
    if (now < 1700000000 || now - last < DAY || sw_pause_get() > now) { next = t + 60000; quiet = 0; return; }
    if (!vfs_stat(P_RUN "/tried", &st) && now - (int64_t)st.mtime < 7200 && now >= (int64_t)st.mtime) { next = t + 60000; return; }
    if (t < (uint64_t)kcmdline_int("software.look_s", 180) * 1000) return;      /* the computer has just been started */
    memset(&in, 0, sizeof in);
    if (sw_info(&in) || !in.net_up) { next = t + 30000; quiet = 0; return; }
    r = apk_net_rx();                                          /* five quiet seconds */
    quiet = rx_ms && t - rx_ms < 3000 && r - rx < (t - rx_ms) * 60 ? quiet + 1 : 0;
    rx = r;
    rx_ms = t;
    if (quiet < 5) return;
    quiet = 0;
    next = t + 60000;
    put(P_RUN "/tried", "1\n", 2);
    ask(0, "@look");
}

static int on, worker;                                         /* the thread runs; the worker it left when it was ended */
static volatile int ending;
static void thread(void *arg)
{
    const char *e = dv_getenv(SW_PROGS_ENV);                   /* the daemon was this same process before: its worker goes on */
    int pid = worker > 0 ? worker : e ? (int)kstrtol(e, 0, 10) : 0, bad = 0, n;
    uint64_t begin = clock_ms() + 1500, wait = begin, top, seen = 0;
    static struct item q[64];
    (void)arg;
    for (;;) {
        for (int i = 0; i < 6 && !ending; i++) task_sleep_ms(100);
        if (ending) {
            worker = pid;
            __atomic_store_n(&on, 0, __ATOMIC_RELEASE);
            return;
        }
        if (pid > 0) {
            int st = 0, w = proc_wait(pid, &st, PROC_WNOHANG);
            if (!w) continue;
            int rc = w == pid && PROC_WIFEXITED(st) ? PROC_WEXITSTATUS(st) : w == pid ? 128 + PROC_WTERMSIG(st) : 0;
            if (rc && rc != 3) klog(KLOG_WARN, "software: programs worker ended with %d", rc);
            bad = rc && rc != 3 ? bad + 1 : 0;
            wait = clock_ms() + (rc == 3 ? 3000 : !bad ? 0 : bad > 6 ? 1800000 : (uint64_t)(5000 << bad));
            pid = 0;
        }
        if (clock_ms() < begin) continue;
        sw_progs_daily();
        n = queue_read(q, 64);
        top = n > 0 ? q[n - 1].seq : 0;
        if (clock_ms() < wait && top <= seen) continue;       /* what went wrong has time; what was asked for just now has not */
        if (n <= 0 && !apk_unfinished() && !apk_wanted() && !apk_base_new()) continue;
        if (top > seen) seen = top;
        struct proc_spawn_opts o;
        char *av[] = { (char *)"dv-software", (char *)"apk", (char *)"--worker", 0 };
        memset(&o, 0, sizeof o);
        o.fd_in = o.fd_out = o.fd_err = -1;
        o.flags = PROC_SPAWN_NO_TTY;
        pid = proc_spawn("/usr/bin/dv-software", av, 0, &o);
        if (pid <= 0) { klog(KLOG_WARN, "software: programs worker can't start (%s)", kstrerror(pid)); wait = clock_ms() + 60000; pid = 0; }
    }
}

void sw_progs_start(void)
{
    if (__atomic_exchange_n(&on, 1, __ATOMIC_ACQ_REL)) return;
    ending = 0;
    if (task_spawn("programs", thread, 0, 256 * 1024) < 0) on = 0;
}
int sw_progs_stop(void)
{
    if (!__atomic_load_n(&on, __ATOMIC_ACQUIRE)) return -1;
    ending = 1;
    for (int i = 0; i < 300 && __atomic_load_n(&on, __ATOMIC_ACQUIRE); i++) task_sleep_ms(10);
    return worker;
}
