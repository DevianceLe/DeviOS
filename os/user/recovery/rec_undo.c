/* rec.h).  One way for the three places that offer it:
 * DeviBuilder's "DeviOS itself" and Settings > Recovery (both through the keeper's own card, which runs `dv-recovery own-back --yes`), and Recovery's
 * screen; `dv-recovery own-back [--list|--yes] [--end-model]` in a Terminal.
 *
 * WHAT GOES BACK: every program, add-on and the core that a change of DeviBuilder's put in (own_all_back: the record of own.h), DeviBuilder's own
 *   window when it is a changed one (KP_DIR/which), and the settings files DeviBuilder itself wrote (own_conf.c: each back to how it was before, each
 *   it made removed; one that somebody else changed or made since is named and left as it is). Settings come first: a program that is put back and starts anew
 *   reads them as they were.
 * WHAT STAYS: the apps the owner made with DeviBuilder (they are not parts of DeviOS), the source of each change (DeviBuilder can put it in again),
 *   documents.  Nothing is restarted: when the core or a running add-on needs it, it says so.
 * THE COPY: before anything moves, OWN_UNDONE holds the record, the sets' bytes, `which`, the settings as they are now and the baseline.  The keeper's
 *   `dv-builder --undo-back` puts that in again (only it may let the kernel take add-ons and a core of the owner's: own.h, the second list).
 * THE MODEL: a program that computes on the graphics card may run through the parts in MODEL (none in this tree).  Putting one of those back
 *   ends it, so that takes a yes of its own (end_model). */
#include "rec.h"
#include "klib.h"
#include "debug.h"
#include "vfs.h"
#include "dvsys.h"
#include "clock.h"
#include "own.h"

#define WHICH "/var/lib/devios/devibuilder/which"
#define NEW   OWN_UNDONE ".new"
static const char *const MODEL[] = { 0 };

static const char *base(const char *p) { const char *b = strrchr(p, '/'); return b ? b + 1 : p; }
static int is_model(const char *path)
{
    for (int i = 0; MODEL[i]; i++) if (!strcmp(base(path), MODEL[i])) return 1;
    return 0;
}
static int window_changed(void)                              /* run=N or trying=N with N > 0 */
{
    void *d = 0;
    size_t n = 0;
    int on = 0;
    if (vfs_read_all(WHICH, &d, &n, 4096) || !d) return 0;
    for (char *s = d; s && *s; s = strchr(s, '\n'), s = s ? s + 1 : 0)
        if ((!strncmp(s, "run=", 4) && kstrtol(s + 4, 0, 10) > 0) || (!strncmp(s, "trying=", 7) && kstrtol(s + 7, 0, 10) > 0)) on = 1;
    kmfree(d);
    return on;
}

int rec_undo_look(struct rec_undo *u)
{
    struct own *o = kzalloc(sizeof *o);
    char w[160], id[24];
    memset(u, 0, sizeof *u);
    if (!o) return -ENOMEM;
    int rc = own_read(o, w, sizeof w);
    u->damaged = rc == -EPROTO;
    u->core = own_core(id, sizeof id) || (u->damaged && (!strncmp(id, "own-", 4) || !strncmp(id, "kept-", 5)));
    for (int i = 0; !rc && i < o->nset; i++) {
        struct own_set *s = &o->set[i];
        if (s->id != o->now && s->id != o->trial) continue;
        for (int j = 0; j < s->nwith; j++) { struct own_change *c = own_change_of(o, s->with[j]); if (c && c->state != OWN_TAKEN_BACK && c->state != OWN_GIVEN_UP) u->changes++; }
        for (int j = 0; j < s->nfile; j++) {
            struct own_file *f = &s->file[j];
            int seen = 0;
            if (f->kind == OWN_CORE) { u->core = 1; continue; }
            if (f->flags & OWN_F_WINDOW) { u->window = 1; continue; }
            for (int k = 0; k < u->nparts && !seen; k++) seen = !strcmp(u->part[k].path, f->path);
            if (seen || u->nparts >= REC_UNDO_PARTS) continue;
            strlcpy(u->part[u->nparts].path, f->path, sizeof u->part[0].path);
            u->part[u->nparts++].kind = f->kind;
            if (is_model(f->path)) {
                if (u->model_names[0]) strlcat(u->model_names, ", ", sizeof u->model_names);
                strlcat(u->model_names, base(f->path), sizeof u->model_names);
                u->model = 1;
            }
        }
    }
    kmfree(o);
    if (rc && rc != -EPROTO) return rc;
    u->window |= window_changed();
    int c = own_conf_look(&u->conf);
    if (c < 0) { klog(KLOG_WARN, "recovery: undo: the settings kept before DeviBuilder's changes cannot be read (%s)", kstrerror(c)); u->conf_bad = 1; c = 0; }
    u->restart = u->core;
    return u->nparts + u->core + u->window + u->damaged + c;
}

void rec_undo_words(const struct rec_undo *u, char *out, size_t cap)
{
    size_t o = 0;
#define W(...) do { if (o < cap) o += (size_t)ksnprintf(out + o, cap - o, __VA_ARGS__); } while (0)
    out[0] = 0;
    if (u->damaged) W("The record of DeviBuilder's changes is damaged: every system file goes back to what DeviOS's signed list says, the kernel too.\n");
    if (u->nparts) W("Programs and add-ons that go back to DeviOS's own:\n");
    for (int i = 0; i < u->nparts; i++) W("    %s%s\n", u->part[i].path, u->part[i].kind == OWN_ADDON ? " (add-on, put back while it runs where it can)" : "");
    if (u->core) W("The kernel's core goes back to DeviOS's own. That needs a restart; DeviOS does not restart by itself.\n");
    if (u->window) W("DeviBuilder's own window goes back to DeviOS's original.\n");
    if (u->conf.nfile > u->conf.nother) {
        char when[40] = "";
        if (u->conf.since) {
            struct clock_tm tm;
            clock_localtime((int64_t)u->conf.since, &tm);
            ksnprintf(when, sizeof when, " on %04d-%02d-%02d %02d:%02d", tm.year, tm.mon, tm.mday, tm.hour, tm.min);
        }
        W("Settings files that DeviBuilder wrote, back to how they were before it%s:\n", when);
    }
    for (int i = 0; i < u->conf.nfile; i++) {
        const struct own_conf_file *f = &u->conf.file[i];
        if (f->how == OWN_CONF_OTHER) continue;
        W("    %s/%s%s\n", own_conf_etc, f->path, f->how == OWN_CONF_MADE ? " (new since then: removed)" : f->how == OWN_CONF_GONE ? " (deleted since then: comes back)" : "");
    }
    if (u->conf.nother) W("Settings files changed by someone else, left as they are:\n");    /* only what DeviBuilder itself wrote goes back (own_conf.c) */
    for (int i = 0; i < u->conf.nfile; i++)
        if (u->conf.file[i].how == OWN_CONF_OTHER) W("    %s/%s (changed by someone else, left as it is)\n", own_conf_etc, u->conf.file[i].path);
    if (u->conf_bad) W("The settings as they were before DeviBuilder's changes cannot be read: settings files stay as they are.\n");
    if (u->model) W("\nThis ends the running model if it runs here (%s is among them).\n", u->model_names);
    W("\nApps you made with DeviBuilder are not part of DeviOS: they stay. DeviBuilder keeps the source of each change, so you can put it in again.\n"
      "A copy of all of it is kept, so this undo can be taken back: dv-builder --undo-back. No network is needed.\n");
#undef W
}

static int keep_copy(char *why, size_t cap)
{
    char p[200];
    int rc;
    own_rm_tree(NEW);
    if ((rc = vfs_mkdir_p(NEW, 0700)) && rc != -EEXIST) { ksnprintf(why, cap, "the copy for taking it back could not be made (%s)", kstrerror(rc)); return rc; }
    struct vfs_stat st;
    rc = 0;
    if (!vfs_lstat(OWN_RECORD, &st)) rc = own_copy_tree(OWN_RECORD, NEW "/record");
    if (!rc && !vfs_lstat(OWN_SETS, &st)) rc = own_copy_tree(OWN_SETS, NEW "/sets");
    if (!rc && !vfs_lstat(WHICH, &st)) rc = own_copy_tree(WHICH, NEW "/which");
    ksnprintf(p, sizeof p, "%lld\n", (long long)clock_time());
    if (!rc) rc = vfs_write_all(NEW "/when", p, strlen(p));
    if (rc) { ksnprintf(why, cap, "the copy for taking it back could not be made (%s): nothing was changed", kstrerror(rc)); own_rm_tree(NEW); }
    return rc;
}

int rec_undo_run(int end_model, rec_prog p, char *why, size_t cap)
{
    static struct rec_undo u;
    int n = rec_undo_look(&u), rc, restart = 0;
    why[0] = 0;
    if (n < 0) { ksnprintf(why, cap, "the record of DeviBuilder's changes cannot be read (%s)", kstrerror(n)); return n; }
    if (!n) { strlcpy(why, "There is nothing to undo: DeviOS has no changes of DeviBuilder's.", cap); klog(KLOG_NOTICE, "recovery: undo all: nothing to undo"); return 2; }
    if (u.model && !end_model) {
        ksnprintf(why, cap, "This ends the running model (%s is among the parts that go back). It needs its own yes; nothing was done.", u.model_names);
        return -EBUSY;
    }
    klog(KLOG_NOTICE, "recovery: undo all DeviBuilder changes: %d parts, core %d, window %d, %d settings files (%d of others left alone)%s", u.nparts, u.core, u.window,
         u.conf.nfile - u.conf.nother, u.conf.nother, u.model ? ", the model ends" : "");
    if (p) p(-1, "Keeping a copy, so that this can be taken back");
    if ((rc = keep_copy(why, cap))) return rc;
    /* 1 the settings: a program that is put back reads them as they were when it starts anew */
    if (u.conf.nfile > u.conf.nother && (rc = own_conf_back(&u.conf, NEW, p, why, cap)) < 0) { own_rm_tree(NEW); return rc; }
    struct vfs_stat st;
    if (u.conf.have && !vfs_lstat(own_conf_dir, &st)) {      /* the baseline goes with the copy: the next change makes a new one */
        char to[200];
        ksnprintf(to, sizeof to, "%s/conf", NEW);
        if (dv_rename(own_conf_dir, to)) { own_copy_tree(own_conf_dir, to); own_rm_tree(own_conf_dir); }
    }
    own_rm_tree(OWN_UNDONE);
    dv_rename(NEW, OWN_UNDONE);
    /* 2 the parts, the core, the window */
    char w[200] = "";
    rc = own_all_back(p, w, sizeof w);
    if (rc < 0) { strlcpy(why, w, cap); klog(KLOG_ERR, "recovery: undo all: %s", w); return rc; }
    restart = rc == 1;
    if (own_not_live[0]) ksnprintf(why, cap, "These add-ons are DeviOS's on the drive again but run on as DeviBuilder's until the restart: %s.", own_not_live);
    klog(KLOG_NOTICE, "recovery: undo all DeviBuilder changes: done%s; the copy is in %s", restart ? ", a restart is needed for the rest" : "", OWN_UNDONE);
    return restart;
}

int rec_undone(char *when, size_t cap)
{
    void *d = 0;
    size_t n = 0;
    if (cap) when[0] = 0;
    if (vfs_read_all(OWN_UNDONE "/when", &d, &n, 64) || !d) return 0;
    int64_t t = (int64_t)kstrtoull(d, 0, 10);
    kmfree(d);
    if (t > 0 && cap) {
        struct clock_tm tm;
        clock_localtime(t, &tm);
        ksnprintf(when, cap, "%04d-%02d-%02d %02d:%02d", tm.year, tm.mon, tm.mday, tm.hour, tm.min);
    }
    return 1;
}
