/* sw_hist.c -- what Software tells the owner, in plain English.
 *
 *   failures       sw_plain(): every failure the updater can hit as "a
 *                  headline\na sentence" (what happened, what happens next or
 *                  what to do); sw_clean() takes raw codes out of any text
 *   history        /var/lib/dvpkg/history.txt: every update and every "go
 *                  back", newest last, at most SWH_KEEP (a release never
 *                  ships this file, so updates leave it alone)
 *   the offer      /var/lib/dvpkg/offer.txt: what the update on offer
 *                  changes, its size and whether it needs a restart (pkg.c
 *                  writes it at each check; the window reads it)
 *   what waits     /var/lib/dvpkg/waiting.txt: why an installed update is
 *                  not finished (a new core, the compositor under open
 *                  programs, a driver in use); pkg.c writes it, the daemon's
 *                  "finish" request clears what it finished
 *   cancel         /var/lib/dvpkg/cancel: the window asks, the run that
 *                  downloads stops before anything is changed
 *   open programs  `app list` / `app quit ID` (the session's own quit: the
 *                  program closes the normal way, never killed)
 *
 * Every function runs in dv-software (ring 3), in any of its modes. */
#include <stdint.h>
#include <stddef.h>
#include "klib.h"
#include "debug.h"
#include "vfs.h"
#include "clock.h"
#include "dvsys.h"
#include "update_int.h"
#include "sw.h"
#include "sw_eng.h"

#define H_FILE  "/var/lib/dvpkg/history.txt"
#define HF_FILE "/var/lib/dvpkg/history-failed.txt"     /* kind 'f', in a file of their own: an older
                                                           dv-software would show them as updates */
#define NOTES_D "/var/lib/dvpkg/notes"
#define NOTES_KEEP 14
#define O_FILE  "/var/lib/dvpkg/offer.txt"
#define W_FILE  "/var/lib/dvpkg/waiting.txt"
#define C_FILE  "/var/lib/dvpkg/cancel"
#define CB_FILE "/var/lib/dvpkg/cancelled"       /* the build a Cancel was for */
#define N_FILE  "/var/lib/dvpkg/now.txt"

/* ================================================================ words */
static int has(const char *s, const char *w) { return s && strstr(s, w) != 0; }

/* "Firefox: the web browser (...)" -> "Firefox"; "The compositor: windows ..." -> "The compositor" */
void sw_human(const char *summary, const char *name, char *out, size_t cap)
{
    const char *c = summary ? strchr(summary, ':') : 0;
    if (name && !strcmp(name, "alpine-base")) { strlcpy(out, "Alpine's libraries", cap); return; }
    if (name && !strcmp(name, "app-chatbubble")) { strlcpy(out, "Chat", cap); return; }      /* as in Start and on its window */
    if (summary && *summary && c && c > summary && (size_t)(c - summary) < cap && c - summary <= 50) {
        memcpy(out, summary, (size_t)(c - summary));
        out[c - summary] = 0;
    } else strlcpy(out, summary ? summary : "", cap);
    /* "Java 21", not "Java 21 (OpenJDK 21.0.13.1, from Alpine)" */
    char *p = strrchr(out, '(');
    if (p && p > out + 1 && p[-1] == ' ') p[-1] = 0;
    if (strlen(out) > 48 && (p = strchr(out, ',')) != 0) *p = 0;         /* "The C compiler, assembler and linker, and ..." */
    if (!out[0] || strlen(out) > 48) strlcpy(out, name ? name : "", cap);
}

const char *sw_human_rest(const char *summary)
{
    const char *c = summary ? strchr(summary, ':') : 0;
    return !summary ? "" : c && c[1] == ' ' && c - summary <= 50 ? c + 2 : summary;
}

/* raw codes out: "Unknown error 77" and "(errno -5)" never reach the owner */
void sw_clean(char *s, size_t cap)
{
    char *p;
    (void)cap;
    while ((p = strstr(s, "Unknown error ")) != 0) {
        char *e = p + 14;
        while (*e == '-' || (*e >= '0' && *e <= '9')) e++;
        static const char rep[] = "an unexpected problem";
        size_t rl = sizeof rep - 1, tail = strlen(e) + 1;
        if ((size_t)(e - p) >= rl) { memcpy(p, rep, rl); memmove(p + rl, e, tail); }
        else { memmove(p, e, tail); }
    }
}

/* one failure in plain English: "headline\nsentence" */
void sw_plain(int rc, const char *why, char *out, size_t cap)
{
    const char *h = "The update did not finish", *t = "Nothing more was changed. Software tries again at its next check.";
    char need[48] = "", tb[160];
    if (rc > 0 && rc != UPD_RERUN) rc = -rc;
    const char *nd = why ? strstr(why, "(") : 0;
    if (why && has(why, " needed)") && nd) {
        size_t k = 0;
        for (const char *q = nd + 1; *q && *q != ' ' && k + 1 < sizeof need; q++) need[k++] = *q;
        need[k] = 0;
        const char *q = nd + 1 + k;
        if (*q == ' ' && (q[1] == 'M' || q[1] == 'K' || q[1] == 'G') && k + 4 < sizeof need) {
            need[k++] = ' '; need[k++] = q[1]; need[k++] = 'B'; need[k] = 0;
        }
    }
    if (rc == UPD_RERUN) {
        h = "Software updated itself";
        t = "It is finishing the update now.";
    } else if (rc == -EAGAIN && has(why, "first time")) {
        h = "This build has just started for the first time";
        t = "DeviOS makes sure that it works before the next update goes in. Try again in a minute.";
    } else if (rc == -ECANCELED) {
        h = "Update cancelled";
        t = "Nothing was changed. Press Update now to start it again.";
    } else if (rc == -ENOSPC || has(why, "free space") || has(why, "No space left")) {
        h = "The disk is full";
        if (need[0]) { ksnprintf(tb, sizeof tb, "The update needs %s free. Delete some files, then try again. Nothing was changed.", need); t = tb; }
        else t = "Delete some files, then try again. Nothing was changed.";
    } else if (rc == -ETIMEDOUT || rc == -ECONNREFUSED || rc == -ENETUNREACH || rc == -EHOSTUNREACH ||
               rc == -ECONNRESET || rc == -ENETDOWN || rc == -ECONNABORTED || rc == -EPIPE ||
               has(why, "can't reach") || has(why, "timed out") || has(why, "resolve") || has(why, "no network")) {
        h = "Can't reach the update server";
        t = "The network or the server is down. Software tries again by itself in a few minutes.";
    } else if (rc == -EBADMSG || has(why, "signature") || has(why, "not the one in") || has(why, "does not match") ||
               has(why, "SHA-256") || has(why, "update key")) {
        h = "The update could not be trusted";
        t = "Its signature or a file did not check out, so nothing was installed. Software tries again later.";
    } else if (rc == -EROFS || ((rc == -EPERM || rc == -EACCES) && !has(why, "is a driver")) || has(why, "write gate") || has(why, "read-only") || has(why, "Read-only")) {
        h = "The disk can't be written right now";
        t = "DeviOS is protecting the disk after a problem. Nothing was changed; a restart usually clears it.";
    } else if ((rc == -EBUSY || rc == -ENOTEMPTY) && (has(why, "is needed by") || has(why, "stays:"))) {
        h = "That can't be changed now";
        strlcpy(tb, why, sizeof tb);
        if (tb[0] >= 'a' && tb[0] <= 'z') tb[0] = (char)(tb[0] - 32);
        size_t l = strlen(tb);
        if (l && l + 1 < sizeof tb && tb[l - 1] != '.') { tb[l] = '.'; tb[l + 1] = 0; }
        t = tb;
    } else if (rc == -EBUSY) {
        h = "Another update is running";
        t = "Wait for it to finish: Software shows how far it is.";
    } else if (has(why, "is a driver")) {
        h = "Drivers go back only with a whole update";
        t = "Use History to go back to the build before the last update.";
    } else if (has(why, "no previous version")) {
        h = "There is nothing to go back to";
        t = "Only the version before the last change is kept.";
    } else if (has(why, "put back") || has(why, "back to") || has(why, "rolled back")) {
        h = "Part of the update was put back";
        t = "It did not install, so the earlier version stays. Updates skip that part until a newer build.";
    } else if (rc == -EPROTO && has(why, "answered")) {
        h = "The update server had a problem";
        t = "Software tries again by itself in a few minutes.";
    } else if (rc == -EPROTO) {
        h = "The update's parts don't fit together";
        t = "Nothing was changed. A newer build fixes this; Software tries again later.";
    } else if (rc == -ENOENT && (has(why, "no longer has") || has(why, "answered 404"))) {
        h = "The update server no longer has this build";
        t = "Software takes the newest build instead at its next check.";
    } else if (rc == -ENOENT && has(why, "package database")) {
        h = "Software has not set up its list yet";
        t = "Check for updates once (Updates, Check now), then try again.";
    } else if (rc == -ERANGE) {
        h = "The server offers an older build";
        t = "DeviOS stays on the build it has. Nothing was changed.";
    } else if (rc == -EFBIG) {
        h = "This update needs a fresh install";
        t = "Its new kernel no longer fits this disk's start area. Nothing was changed.";
    } else if (rc == -ENOMEM) {
        h = "Not enough memory";
        t = "Close some programs, then try again. Nothing was changed.";
    } else if (rc == -ENODEV) {
        h = "Nothing is installed here";
        t = "This copy of DeviOS runs from the network: every restart starts the newest build.";
    } else if (rc == -EINTR) {
        h = "The update was stopped";
        t = "Nothing more was changed.";
    } else if (rc == -EIO || has(why, "cannot write") || has(why, "cannot keep") || has(why, "cannot put")) {
        h = "The disk had a problem";
        t = "The update stopped. Software tries again at its next check.";
    } else if (has(why, "failed core") || has(why, "did not start on this computer")) {
        h = "The new core did not start";
        t = "DeviOS went back to the build it had. Updates skip that build.";
    }
    ksnprintf(out, cap, "%s\n%s", h, t);
    sw_clean(out, cap);
}

/* the headline and the sentence of a status error ("" for the headline when it is one sentence) */
void sw_plain_split(const char *err, char *head, size_t hc, char *text, size_t tc)
{
    const char *nl = err ? strchr(err, '\n') : 0;
    if (nl) {
        size_t k = (size_t)(nl - err);
        if (k >= hc) k = hc - 1;
        memcpy(head, err, k);
        head[k] = 0;
        strlcpy(text, nl + 1, tc);
    } else {
        strlcpy(head, "The update did not finish", hc);
        if (err && *err) {             /* an older dv-software's raw text: in words */
            char p[200];
            sw_plain(0, err, p, sizeof p);
            sw_plain_split(p, head, hc, text, tc);
            return;
        }
        strlcpy(text, "Software tries again at its next check.", tc);
    }
    sw_clean(text, tc);
}

/* ============================================================== history */
static void field(char *dst, size_t cap, const char *s)
{
    size_t k = 0;
    for (; s && *s && k + 1 < cap; s++) dst[k++] = *s == '\t' || *s == '\n' || *s == '\r' ? ' ' : *s;
    dst[k] = 0;
}

static int parse_line(char *l, struct sw_hist *h)
{
    char *f[11];
    int n = 0;
    memset(h, 0, sizeof *h);
    f[n++] = l;
    for (char *p = l; *p && n < 11; p++) if (*p == '\t') { *p = 0; f[n++] = p + 1; }
    if (n < 9) return -1;
    h->when = (int64_t)kstrtoll(f[0], 0, 10);
    h->kind = f[1][0];
    strlcpy(h->from, f[2], sizeof h->from);
    h->from_n = (int)kstrtol(f[3], 0, 10);
    strlcpy(h->to, f[4], sizeof h->to);
    h->to_n = (int)kstrtol(f[5], 0, 10);
    h->restart = (int)kstrtol(f[6], 0, 10);
    h->by_auto = f[7][0] == 'a';
    h->bytes = (uint64_t)kstrtoll(f[8], 0, 10);
    if (n > 9) strlcpy(h->parts, f[9], sizeof h->parts);
    if (n > 10) strlcpy(h->notes, f[10], sizeof h->notes);
    return h->to[0] ? 0 : -1;
}

/* every entry of one file, newest first; the count */
static int hist_load(const char *file, struct sw_hist *v, int max)
{
    void *d = 0;
    size_t n = 0;
    int cnt = 0;
    if (vfs_read_all(file, &d, &n, 1u << 20) || !d) return 0;
    char *s = d;
    s[n] = 0;                      /* vfs_read_all leaves room for the NUL */
    /* oldest first in the file: fill, then reverse */
    for (char *l = s; l && *l; ) {
        char *e = strchr(l, '\n');
        if (e) *e = 0;
        struct sw_hist h;
        if (!parse_line(l, &h)) {
            if (cnt < max) v[cnt++] = h;
            else { memmove(&v[0], &v[1], sizeof *v * (size_t)(max - 1)); v[max - 1] = h; }
        }
        l = e ? e + 1 : 0;
    }
    kmfree(d);
    for (int i = 0; i < cnt / 2; i++) { struct sw_hist t = v[i]; v[i] = v[cnt - 1 - i]; v[cnt - 1 - i] = t; }
    return cnt;
}

/* what happened and what did not, newest first (kinds 'u', 'b' and 'f': an update that failed) */
int sw_hist_load(struct sw_hist *v, int max)
{
    struct sw_hist *f = kcalloc(SWH_KEEP, sizeof *f);
    int n = hist_load(H_FILE, v, max), nf = f ? hist_load(HF_FILE, f, SWH_KEEP) : 0;
    for (int i = 0, at = 0; i < nf; i++) {
        while (at < n && v[at].when >= f[i].when) at++;
        if (at >= max) break;
        if (n < max) n++;
        memmove(&v[at + 1], &v[at], sizeof *v * (size_t)(n - 1 - at));
        v[at] = f[i];
    }
    kmfree(f);
    return n;
}

static void hist_save_to(const char *file, struct sw_hist *v, int cnt)          /* v newest first */
{
    size_t cap = (size_t)cnt * (sizeof v[0] + 64) + 16, o = 0;
    char *b = kmalloc(cap);
    if (!b) return;
    for (int i = cnt - 1; i >= 0; i--) {
        struct sw_hist *h = &v[i];
        char pa[sizeof h->parts], no[sizeof h->notes];
        field(pa, sizeof pa, h->parts);
        field(no, sizeof no, h->notes);
        o += (size_t)ksnprintf(b + o, cap - o, "%lld\t%c\t%s\t%d\t%s\t%d\t%d\t%s\t%llu\t%s\t%s\n", (long long)h->when,
                               h->kind ? h->kind : 'u', h->from, h->from_n, h->to, h->to_n, h->restart,
                               h->by_auto ? "auto" : "you", (unsigned long long)h->bytes, pa, no);
        if (o >= cap) { o = cap - 1; break; }
    }
    char tmp[80];
    ksnprintf(tmp, sizeof tmp, "%s.new", file);
    vfs_mkdir_p("/var/lib/dvpkg", 0755);
    if (!vfs_write_all(tmp, b, o)) vfs_rename(tmp, file);
    kmfree(b);
}
static void hist_save(struct sw_hist *v, int cnt) { hist_save_to(H_FILE, v, cnt); }

/* 1 when it is new (an update is written once, however often a run reports it) */
int sw_hist_add(const struct sw_hist *h)
{
    struct sw_hist *v = kcalloc(SWH_KEEP + 1, sizeof *v);
    if (!v) return 0;
    int n = hist_load(H_FILE, v + 1, SWH_KEEP);
    if (n && v[1].kind == h->kind && !strcmp(v[1].to, h->to) && !strcmp(v[1].from, h->from) && h->when - v[1].when < 600) {
        kmfree(v);
        return 0;
    }
    v[0] = *h;
    if (!v[0].when) v[0].when = clock_time();
    hist_save(v, n + 1 > SWH_KEEP ? SWH_KEEP : n + 1);
    kmfree(v);
    klog(KLOG_NOTICE, "software: history %s %s -> %s restart %s by %s", h->kind == 'b' ? "back" : "update",
         h->from, h->to, h->restart ? "yes" : "no", h->by_auto ? "auto" : "you");
    return 1;
}

/* the newest entry into build to: its restart (2: it finished without one after all) */
void sw_hist_set_restart(const char *to, int restart)
{
    struct sw_hist *v = kcalloc(SWH_KEEP, sizeof *v);
    if (!v) return;
    int n = hist_load(H_FILE, v, SWH_KEEP);
    for (int i = 0; i < n; i++)
        if (!strcmp(v[i].to, to)) {
            if (v[i].restart != restart) { v[i].restart = restart; hist_save(v, n); }
            break;
        }
    kmfree(v);
}

/* an update that failed.  err: sw_plain's "headline\nsentence".  The automatic mode tries again every few
 * minutes, so a build and a reason have one line, the first time's */
void sw_hist_failed(const char *from, int from_n, const char *to, int to_n, const char *err, int by_auto)
{
    struct sw_hist *v = kcalloc(SWH_KEEP + 1, sizeof *v);
    if (!v) return;
    struct sw_hist *h = &v[0];
    char head[100], text[200];
    sw_plain_split(err, head, sizeof head, text, sizeof text);
    h->kind = 'f';
    h->when = clock_time();
    strlcpy(h->from, from, sizeof h->from);
    h->from_n = from_n;
    strlcpy(h->to, to, sizeof h->to);
    h->to_n = to_n;
    h->by_auto = by_auto;
    ksnprintf(h->notes, sizeof h->notes, "%s\x1f%s", head, text);
    int n = hist_load(HF_FILE, v + 1, SWH_KEEP);
    for (int i = 1; i <= n; i++)
        if (!strcmp(v[i].to, to) && !strcmp(v[i].notes, h->notes)) { kmfree(v); return; }
    hist_save_to(HF_FILE, v, n + 1 > SWH_KEEP / 2 ? SWH_KEEP / 2 : n + 1);
    klog(KLOG_NOTICE, "software: history failed %s -> %s by %s", from, to, by_auto ? "auto" : "you");
    kmfree(v);
}

/* a build's notes in full, one a line, as its manifest has them (the history's line has room for the
 * beginnings only); the newest NOTES_KEEP builds' stay */
void sw_notes_keep(const char *build, const char *notes)
{
    char p[96], old[96] = "", *names = 0;
    void *d = 0;
    size_t n = 0, l = notes ? strlen(notes) : 0;
    if (!build || !build[0] || strchr(build, '/') || !l) return;
    ksnprintf(p, sizeof p, NOTES_D "/%s.txt", build);
    int same = !vfs_read_all(p, &d, &n, 256 * 1024) && n == l && !memcmp(d, notes, l);
    kmfree(d);
    if (same) return;
    vfs_mkdir_p(NOTES_D, 0755);
    if (vfs_write_all(p, notes, l)) { vfs_unlink(p); return; }
    int cnt = upd_dir_names(NOTES_D, &names);
    uint64_t oldest = 0;
    int k = 0;
    for (char *s = names; s && k < cnt; k++, s += strlen(s) + 1) {
        char q[96];
        struct vfs_stat sb;
        ksnprintf(q, sizeof q, NOTES_D "/%s", s);
        if (vfs_stat(q, &sb) || !strcmp(q, p)) continue;
        if (!old[0] || (uint64_t)sb.mtime < oldest) { oldest = (uint64_t)sb.mtime; strlcpy(old, q, sizeof old); }
    }
    if (cnt > NOTES_KEEP && old[0]) vfs_unlink(old);
    kmfree(names);
}

/* the build the rollback copy can go back to (previous/_release/build: to=<it> from=<the installed>) */
int sw_back_target(const char *installed, char *to, size_t cap, int *restart)
{
    void *d = 0;
    size_t n = 0;
    char from[40] = "", t[40] = "", k[8] = "0";
    struct vfs_stat ub;
    if (!vfs_stat("/var/lib/dvpkg/previous/_release/undo", &ub)) return 0;   /* a newer one a rollback left */
    if (vfs_read_all("/var/lib/dvpkg/previous/_release/build", &d, &n, 4096) || !d) return 0;
    char *s = d;
    s[n] = 0;
    for (char *l = s; l && *l; ) {
        char *e = strchr(l, '\n');
        if (e) *e = 0;
        if (!strncmp(l, "to=", 3)) strlcpy(t, l + 3, sizeof t);
        else if (!strncmp(l, "from=", 5)) strlcpy(from, l + 5, sizeof from);
        else if (!strncmp(l, "kernel=", 7)) strlcpy(k, l + 7, sizeof k);
        l = e ? e + 1 : 0;
    }
    kmfree(d);
    if (!t[0] || !from[0] || strcmp(from, installed)) return 0;
    strlcpy(to, t, cap);
    if (restart) *restart = k[0] == '1';
    return 1;
}

/* ================================================================ the offer */
int sw_offer_load(struct sw_offer *o)
{
    void *d = 0;
    size_t n = 0;
    memset(o, 0, sizeof *o);
    if (vfs_read_all(O_FILE, &d, &n, 256 * 1024) || !d) return -1;
    char *s = d;
    s[n] = 0;
    for (char *l = s; l && *l; ) {
        char *e = strchr(l, '\n');
        if (e) *e = 0;
        if (!strncmp(l, "build=", 6)) strlcpy(o->build, l + 6, sizeof o->build);
        else if (!strncmp(l, "restart=", 8)) o->restart = (int)kstrtol(l + 8, 0, 10);
        else if (!strncmp(l, "bytes=", 6)) o->bytes = (uint64_t)kstrtoll(l + 6, 0, 10);
        else if (!strncmp(l, "live=", 5)) o->live = l[5] == '1';
        else if (!strncmp(l, "why=", 4)) strlcpy(o->why, l + 4, sizeof o->why);
        else if (!strncmp(l, "part=", 5) && o->n < SWO_MAX) {
            struct sw_offer_part *p = &o->p[o->n];
            char *f[4];
            int k = 0;
            f[k++] = l + 5;
            for (char *q = l + 5; *q && k < 4; q++) if (*q == '\t') { *q = 0; f[k++] = q + 1; }
            if (k == 4) {
                p->act = f[0][0];
                strlcpy(p->name, f[1], sizeof p->name);
                p->bytes = (uint64_t)kstrtoll(f[2], 0, 10);
                sw_human(f[3], f[1], p->human, sizeof p->human);
                strlcpy(p->summary, f[3], sizeof p->summary);
                o->n++;
            }
        }
        l = e ? e + 1 : 0;
    }
    kmfree(d);
    return o->build[0] ? 0 : -1;
}

void sw_offer_write(const char *text) { vfs_write_all(O_FILE, text, strlen(text)); }
void sw_offer_drop(void) { vfs_unlink(O_FILE); }

/* ============================================================== what waits */
int sw_wait_load(char *build, size_t bcap, struct sw_wait *v, int max)
{
    void *d = 0;
    size_t n = 0;
    int cnt = 0;
    if (build && bcap) build[0] = 0;
    if (vfs_read_all(W_FILE, &d, &n, 64 * 1024) || !d) return 0;
    char *s = d;
    s[n] = 0;
    for (char *l = s; l && *l; ) {
        char *e = strchr(l, '\n');
        if (e) *e = 0;
        if (!strncmp(l, "build=", 6)) { if (build) strlcpy(build, l + 6, bcap); }
        else if (l[0] && l[1] == '\t' && cnt < max) {
            struct sw_wait *w = &v[cnt];
            char *f[5];
            int k = 0;
            memset(w, 0, sizeof *w);
            w->kind = l[0];
            f[k++] = l + 2;
            for (char *q = l + 2; *q && k < 5; q++) if (*q == '\t') { *q = 0; f[k++] = q + 1; }
            strlcpy(w->id, f[0], sizeof w->id);
            if (k > 1) strlcpy(w->from, f[1], sizeof w->from);
            if (k > 2) strlcpy(w->to, f[2], sizeof w->to);
            if (k > 3) strlcpy(w->pkg, f[3], sizeof w->pkg);
            if (k > 4) strlcpy(w->what, f[4], sizeof w->what);
            cnt++;
        }
        l = e ? e + 1 : 0;
    }
    kmfree(d);
    return cnt;
}

void sw_wait_write(const char *build, const struct sw_wait *v, int n)
{
    if (!n) { vfs_unlink(W_FILE); return; }
    size_t cap = 64 + (size_t)n * sizeof *v, o = 0;
    char *b = kmalloc(cap);
    if (!b) return;
    o += (size_t)ksnprintf(b, cap, "build=%s\n", build);
    for (int i = 0; i < n && o < cap; i++)
        o += (size_t)ksnprintf(b + o, cap - o, "%c\t%s\t%s\t%s\t%s\t%s\n", v[i].kind, v[i].id, v[i].from, v[i].to,
                               v[i].pkg, v[i].what);
    if (o >= cap) o = cap - 1;
    vfs_write_all(W_FILE, b, o);
    kmfree(b);
}

/* ================================================================ cancel */
static uint64_t cancel_ms;
static int cancel_seen;

int sw_cancelled(const char *build)
{
    void *d = 0;
    size_t n = 0;
    int r = !vfs_read_all(CB_FILE, &d, &n, 64) && n && strlen(build) == n && !memcmp(d, build, n);
    kmfree(d);
    return r;
}

void sw_cancelled_set(const char *build)
{
    if (build) vfs_write_all(CB_FILE, build, strlen(build));
    else vfs_unlink(CB_FILE);
}

int sw_now_load(char *what, size_t cap, char *parts, size_t pcap)
{
    void *d = 0;
    size_t n = 0;
    what[0] = parts[0] = 0;
    if (vfs_read_all(N_FILE, &d, &n, 4096) || !n) { kmfree(d); return 0; }
    char *s = d, *e;
    s[n] = 0;
    if ((e = strchr(s, '\n'))) { *e = 0; strlcpy(parts, e + 1, pcap); }
    strlcpy(what, s, cap);
    kmfree(d);
    return what[0] != 0;
}

void sw_cancel_ask(void)
{
    vfs_mkdir_p("/var/lib/dvpkg", 0755);
    vfs_write_all(C_FILE, "cancel\n", 7);
    klog(KLOG_NOTICE, "software: cancel asked");
}

void sw_cancel_clear(void) { vfs_unlink(C_FILE); cancel_seen = 0; cancel_ms = 0; }

/* at most every 300 ms a look at the disk */
int sw_cancel_asked(void)
{
    uint64_t now = clock_ms();
    if (cancel_seen) return 1;
    if (cancel_ms && now - cancel_ms < 300) return 0;
    cancel_ms = now;
    struct vfs_stat sb;
    if (!vfs_stat(C_FILE, &sb)) cancel_seen = 1;
    return cancel_seen;
}

/* ========================================================= open programs */
#define NR_fork   57
#define NR_execve 59
#define NR_wait4  61
#define NR_dup2   33

/* run /bin/app with args; its output into buf (NUL-terminated); exit status or -errno */
static int app_cmd(const char *a1, const char *a2, char *buf, size_t cap)
{
    int fds[2];
    struct vfs_stat sb;
    const char *exe = !vfs_stat("/bin/app", &sb) ? "/bin/app" : "/usr/bin/app";
    if (buf && cap) buf[0] = 0;
    if (dv_pipe2(fds, DV_O_CLOEXEC) < 0) return -EIO;
    long pid = dv_syscall(NR_fork, 0, 0, 0, 0, 0, 0);
    if (pid < 0) { dv_close(fds[0]); dv_close(fds[1]); return (int)pid; }
    if (pid == 0) {
        char *av[4];
        av[0] = "app";
        av[1] = (char *)a1;
        av[2] = (char *)a2;
        av[3] = 0;
        int nul = dv_open("/dev/null", 0, 0);
        if (nul >= 0) dv_syscall(NR_dup2, nul, 0, 0, 0, 0, 0);
        dv_syscall(NR_dup2, fds[1], 1, 0, 0, 0, 0);
        dv_syscall(NR_execve, (long)exe, (long)av, (long)dv_environ, 0, 0, 0);
        dv_exit_group(127);
    }
    dv_close(fds[1]);
    size_t o = 0;
    char tmp[512];
    for (;;) {
        long r = dv_read(fds[0], tmp, sizeof tmp);
        if (r <= 0) break;
        for (long i = 0; i < r && buf && o + 1 < cap; i++) buf[o++] = tmp[i];
    }
    if (buf && cap) buf[o] = 0;
    dv_close(fds[0]);
    int st = 0;
    dv_syscall(NR_wait4, pid, (long)&st, 0, 0, 0, 0);
    return (st >> 8) & 0xff;
}

/* the apps with windows open now (but Software itself and the desktop's own programs) */
int sw_open_apps(struct sw_openapp *v, int max)
{
    char *b = kmalloc(16384);
    int n = 0;
    if (!b) return 0;
    app_cmd("list", 0, b, 16384);
    char *end = b + strlen(b);
    /* "running <id> pid N version V running windows N" */
    for (char *l = b; l && *l; ) {
        char *e = strchr(l, '\n');
        if (e) *e = 0;
        if (!strncmp(l, "running ", 8) && n < max) {
            char id[32];
            const char *p = l + 8, *w = strstr(l, " windows ");
            size_t k = 0;
            while (*p && *p != ' ' && k + 1 < sizeof id) id[k++] = *p++;
            id[k] = 0;
            int nw = w ? (int)kstrtol(w + 9, 0, 10) : 0;
            int dup = 0;
            for (int i = 0; i < n; i++) if (!strcmp(v[i].id, id)) { v[i].windows += nw; dup = 1; }
            /* the chat bubble is part of the desktop: its window is always there, mostly hidden */
            if (!dup && nw > 0 && strcmp(id, "update") && strcmp(id, "dvshell") && strcmp(id, "dvcomp") && strcmp(id, "chatbubble")) {
                strlcpy(v[n].id, id, sizeof v[n].id);
                strlcpy(v[n].name, id, sizeof v[n].name);
                v[n].windows = nw;
                n++;
            }
        }
        l = e ? e + 1 : 0;
    }
    /* their names: "<id>  <name, 22 wide> program ..." (the first lines) */
    for (char *l = b; *l; ) {
        char *e = l + strlen(l);
        for (int i = 0; i < n; i++) {
            size_t il = strlen(v[i].id);
            if (!strncmp(l, v[i].id, il) && l[il] == ' ' && strncmp(l, "running ", 8)) {
                const char *p = l + il;
                while (*p == ' ') p++;
                char nm[48];
                size_t k = 0;
                while (*p && k + 1 < sizeof nm && !(p[0] == ' ' && p[1] == ' ') &&
                       strncmp(p, " program", 8) && strncmp(p, " manifest", 9) && strncmp(p, " built-in", 9))
                    nm[k++] = *p++;
                nm[k] = 0;
                if (k) strlcpy(v[i].name, nm, sizeof v[i].name);
            }
        }
        l = e + 1;
        if (l >= end) break;
    }
    kmfree(b);
    return n;
}

/* a window with something that is not saved, by its title: "*Untitled - Editor", as most programs write it ("● x" and
 * "x [modified]" too); its program's name in who */
int sw_unsaved(char *who, size_t cap)
{
    char *b = kmalloc(32768);
    int r = 0;
    who[0] = 0;
    if (!b) return 0;
    app_cmd("session", 0, b, 32768);
    /* {"key":...,"app":"editor",...,"title":"*x"}: what belongs to the title goes up to its end quote */
    for (char *p = strstr(b, "\"windows\":["), *t; p && !r && (t = strstr(p, "\"title\":\"")); p = t) {
        t += 9;
        char *e = t, *a = 0;
        while (*e && *e != '"') e += *e == '\\' && e[1] ? 2 : 1;
        char was = *e;
        *e = 0;
        r = t[0] == '*' || !strncmp(t, "\xE2\x97\x8F", 3) || strstr(t, "[modified]") || strstr(t, "[Modified]");
        for (char *q = p; r && (q = strstr(q, "\"app\":\"")) && q < t; q += 7) a = q + 7;
        if (a) { size_t k = 0; while (a[k] && a[k] != '"' && k + 1 < cap) { who[k] = a[k]; k++; } who[k] = 0; }
        *e = was;
        if (was) t = e + 1; else break;
    }
    kmfree(b);
    if (who[0]) {                           /* its name, as the Start menu has it */
        struct sw_openapp *v = kcalloc(16, sizeof *v);
        int n = v ? sw_open_apps(v, 16) : 0;
        for (int i = 0; i < n; i++) if (!strcmp(v[i].id, who)) { strlcpy(who, v[i].name, cap); break; }
        kmfree(v);
    }
    return r;
}

/* auto-update: does this program have work that is not saved?  Its toolkit says so (/run/dv-unsaved/<pid>, ui_app_set_unsaved;
 * a file whose process is gone goes), or one of its windows' titles does, as sw_unsaved reads them.  term-hold: Terminal has
 * while a command runs in one of its windows: quitting it would end that command (sw_term_cmd_runs) */
int sw_app_unsaved(const char *id)
{
    if (!strcmp(id, "terminal") && sw_term_cmd_runs()) return 1;
    char *names = 0, p[64], pp[32];
    int r = 0, n = upd_dir_names("/run/dv-unsaved", &names);
    const char *x = names;
    for (int i = 0; i < n && !r; i++, x += strlen(x) + 1) {
        void *d = 0;
        size_t dn = 0;
        struct vfs_stat sb;
        ksnprintf(p, sizeof p, "/run/dv-unsaved/%s", x);
        ksnprintf(pp, sizeof pp, "/proc/%s/stat", x);
        if (vfs_stat(pp, &sb)) { vfs_unlink(p); continue; }     /* it ended (or crashed) */
        if (!vfs_read_all(p, &d, &dn, 64) && d) r = dn == strlen(id) && !memcmp(d, id, dn);
        kmfree(d);
    }
    kmfree(names);
    if (r) return 1;
    char *b = kmalloc(32768);
    if (!b) return 0;
    app_cmd("session", 0, b, 32768);
    /* {"key":...,"app":"<id>",...,"title":"*x"}: each window's object, its app and its title */
    char want[64];
    ksnprintf(want, sizeof want, "\"app\":\"%s\"", id);
    for (char *q = strstr(b, "\"windows\":["), *a; q && !r && (a = strstr(q, want)); q = a + 1) {
        char *t = strstr(a, "\"title\":\""), *nx = strstr(a + 1, "\"app\":\"");
        if (!t || (nx && nx < t)) continue;
        t += 9;
        r = t[0] == '*' || !strncmp(t, "\xE2\x97\x8F", 3) || !strncmp(t, "[modified]", 10);
        char *e = t;
        while (*e && *e != '"') e += *e == '\\' && e[1] ? 2 : 1;
        char was = *e;
        *e = 0;
        r = r || strstr(t, "[modified]") || strstr(t, "[Modified]");
        *e = was;
    }
    kmfree(b);
    return r;
}

/* auto-update: is a process of this program running?  ("running <id> pid N ...", the session's list) */
int sw_app_running(const char *id)
{
    char *b = kmalloc(16384), want[48];
    int r = 0;
    if (!b) return 0;
    app_cmd("list", 0, b, 16384);
    ksnprintf(want, sizeof want, "running %s ", id);
    for (char *l = b; l && *l && !r; ) {
        r = !strncmp(l, want, strlen(want));
        l = strchr(l, '\n');
        if (l) l++;
    }
    kmfree(b);
    return r;
}

/* the session's normal quit: the program's windows are asked to close */
int sw_app_quit(const char *id)
{
    klog(KLOG_NOTICE, "software: asking %s to quit", id);
    return app_cmd("quit", id, 0, 0);
}

/* a program that was just added: "Open" in its row */
int sw_app_launch(const char *id) { return app_cmd("launch", id, 0, 0); }
