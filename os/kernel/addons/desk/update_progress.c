/* update_progress.c -- what an update installs and how
 * far it is (update_progress.h).  the kernel's update toast is
 * gone (it had no surface; Software shows the progress, and
 * an automatic update sends one notice), so this file keeps only the state
 * and update_progress_view.  What the toast showed:
 *
 * The owner: "on the software update notification show what it's installing
 * and show progress".  The toast shows the build, up to three titles from the
 * release's notes ("and N more"), a bar and the stage: Downloading (MB of MB,
 * speed), Installing (files x of y), Applying the core patch, then "Installed,
 * no restart needed" or "Restart to finish" with Restart now / Later.  Its x
 * dismisses it; the tray's update button brings it back; a click elsewhere on
 * it opens Software Update.  The Software Update window shows the same
 * (update_app.c, through update_progress_view).
 *
 * update_progress() runs in the updater's task; the readers are other tasks.
 * The state between them is a sequence lock: one writer that never waits,
 * and a reader that keeps its last good copy. */
#include <stdint.h>
#include <stddef.h>
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "ui.h"
#include "ui_priv.h"
#include "update.h"
#include "update_progress.h"


struct upr_state {
    uint32_t gen, run, reoffer;
    int stage, active, number, restart, quarter;
    uint64_t done, total, win_ms, win_b, speed;     /* speed: bytes/s */
    char id[40], label[120];
    int ntitles, nmore;
    char titles[3][120];
};
static struct upr_state S;
static volatile uint32_t seq;

static void wbegin(void) { seq++; __asm__ volatile ("" ::: "memory"); }
static void wend(void) { __asm__ volatile ("" ::: "memory"); seq++; }

static int snap(struct upr_state *o)
{
    uint32_t a = seq;
    __asm__ volatile ("" ::: "memory");
    if (a & 1) return -1;
    memcpy(o, &S, sizeof *o);
    __asm__ volatile ("" ::: "memory");
    return seq == a ? 0 : -1;
}

/* the notes' titles: update_notes.c (dv-software shows them too) */

/* ------------------------------------------------------------ the text */
static void size2(uint64_t a, uint64_t b, char *out, size_t cap)    /* "12.3 of 48.0 MB", "310 of 998 KB" */
{
    if (b >= 1048576)
        ksnprintf(out, cap, "%llu.%llu of %llu.%llu MB", (unsigned long long)(a / 1048576),
                  (unsigned long long)(a % 1048576 * 10 / 1048576), (unsigned long long)(b / 1048576),
                  (unsigned long long)(b % 1048576 * 10 / 1048576));
    else ksnprintf(out, cap, "%llu of %llu KB", (unsigned long long)(a / 1024), (unsigned long long)((b + 1023) / 1024));
}

static void text_of(const struct upr_state *s, char *t, size_t cap)
{
    char a[48], sp[24] = "";
    switch (s->stage) {
    case UPR_BEGIN: ksnprintf(t, cap, "Getting ready"); break;
    case UPR_DOWNLOAD:
        size2(s->done, s->total, a, sizeof a);
        if (s->speed >= 1048576)
            ksnprintf(sp, sizeof sp, " \xC2\xB7 %llu.%llu MB/s", (unsigned long long)(s->speed / 1048576),
                      (unsigned long long)(s->speed % 1048576 * 10 / 1048576));
        else if (s->speed) ksnprintf(sp, sizeof sp, " \xC2\xB7 %llu KB/s", (unsigned long long)(s->speed / 1024));
        ksnprintf(t, cap, "Downloading %s%s", a, sp);
        break;
    case UPR_INSTALL:
        ksnprintf(t, cap, "Installing %llu of %llu files", (unsigned long long)s->done, (unsigned long long)s->total);
        break;
    case UPR_CORE: ksnprintf(t, cap, "%s", s->label[0] ? s->label : "Applying the core patch"); break;
    case UPR_DONE: ksnprintf(t, cap, "%s", s->restart ? "Restart to finish" : "Installed, no restart needed"); break;
    case UPR_FAILED: ksnprintf(t, cap, "Did not work: %s", s->label); break;
    default: t[0] = 0;
    }
}

static int permille_of(const struct upr_state *s)
{
    if (s->stage == UPR_DOWNLOAD || s->stage == UPR_INSTALL)
        return s->total ? (int)(s->done > s->total ? 1000 : s->done * 1000 / s->total) : 0;
    if (s->stage == UPR_CORE) return -1;
    return s->stage == UPR_DONE ? 1000 : 0;
}

static void view_of(const struct upr_state *s, struct upr_view *v)
{
    memset(v, 0, sizeof *v);
    v->gen = s->gen;
    v->stage = s->stage;
    v->permille = permille_of(s);
    v->restart = s->restart;
    if (s->number > 0) ksnprintf(v->build, sizeof v->build, "Build %d", s->number);
    else ksnprintf(v->build, sizeof v->build, "build %s", s->id);
    text_of(s, v->text, sizeof v->text);
    v->ntitles = s->ntitles;
    v->nmore = s->nmore;
    for (int i = 0; i < s->ntitles && i < 3; i++) strlcpy(v->titles[i], s->titles[i], sizeof v->titles[i]);
}

static struct upr_state last;             /* the reader's last good copy */

void update_progress_view(struct upr_view *v)
{
    struct upr_state s;
    if (!snap(&s)) last = s;
    view_of(&last, v);
}

/* ------------------------------------------------------------ the updater's calls */
void update_progress(int stage, uint64_t done, uint64_t total, const char *label)
{
    if (stage < UPR_BEGIN || stage > UPR_FAILED) return;
    if (stage != UPR_BEGIN && stage != UPR_DONE && !S.active) return;    /* not inside a run */
    uint64_t now = clock_ms();
    int logit = stage != S.stage;
    wbegin();
    if (stage == UPR_BEGIN) {
        S.run++;
        S.active = 1;
        S.number = (int)done;
        S.restart = 0;
        S.speed = 0;
        S.win_ms = 0;
        S.label[0] = 0;
        const char *e = label ? strchr(label, '\n') : 0;
        size_t k = label ? (e ? (size_t)(e - label) : strlen(label)) : 0;
        if (k > sizeof S.id - 1) k = sizeof S.id - 1;
        if (label) memcpy(S.id, label, k);
        S.id[k] = 0;
        S.ntitles = update_notes_titles(e ? e + 1 : "", S.titles, 3, &S.nmore);
    } else if (stage == UPR_DOWNLOAD) {
        if (S.stage != UPR_DOWNLOAD || done < S.win_b || !S.win_ms) { S.win_ms = now; S.win_b = done; S.quarter = 0; }
        else if (now - S.win_ms >= 1000) {         /* bytes/s over about a second, smoothed */
            uint64_t sp = (done - S.win_b) * 1000 / (now - S.win_ms);
            S.speed = S.speed ? (S.speed + sp) / 2 : sp;
            S.win_ms = now;
            S.win_b = done;
        }
    } else if (stage == UPR_DONE) {
        S.active = 0;
        S.restart = total != 0;
        if (S.restart) S.reoffer++;
        if (label && *label && strcmp(label, S.id)) {   /* a restart offered for another build (after a boot) */
            strlcpy(S.id, label, sizeof S.id);
            S.number = 0;
            S.ntitles = S.nmore = 0;
        }
    } else if (stage == UPR_FAILED) S.active = 0;
    if (stage == UPR_INSTALL || stage == UPR_CORE || stage == UPR_FAILED) {
        if (label) strlcpy(S.label, label, sizeof S.label);
        else S.label[0] = 0;
        if (stage != UPR_INSTALL) S.speed = 0;
    }
    if (stage != UPR_BEGIN) { S.done = done; S.total = total; }
    else S.done = S.total = 0;
    if (stage != S.stage) S.quarter = 0;
    S.stage = stage;
    int q = (stage == UPR_DOWNLOAD || stage == UPR_INSTALL) && total ? (int)(done * 4 / total) : 0;
    if (q > S.quarter) { S.quarter = q; logit = 1; }
    S.gen++;
    wend();
    if (logit) {
        char t[120];
        text_of(&S, t, sizeof t);
        static const char *const nm[7] = { "?", "begin", "download", "install", "core", "done", "failed" };
        if (stage == UPR_BEGIN)
            klog(KLOG_INFO, "update-progress: begin %s (number %d), %d titles and %d more", S.id, S.number, S.ntitles, S.nmore);
        else klog(KLOG_INFO, "update-progress: %s %s", nm[stage], t);
    }
}
