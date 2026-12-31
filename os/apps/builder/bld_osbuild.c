/* bld_osbuild.c -- building DeviOS's parts in the project DeviOS (builder.h).  The keeper builds only what hangs on the owner's changes, with
 * DeviOS's own compiler, behind the fence; that takes minutes, not seconds, so the panel and the row over the talk say how far it is.
 *   1  W_PARTS   which parts hang on what was changed        2  W_KIT KK_BUILD   builds them
 *   3  W_KIT KK_TRY   what has no window (an add-on of the kernel, its core) is held against the running one; nothing is loaded */
#include "builder.h"

static struct part { char path[160], plain[100]; int kind, flags, built; } part[64];     /* built: KB_* */
static int nparts;
static struct answer *going;
static struct sb out, tried;                                 /* the build's lines; the try's */
static int nerr, by_model, pct, good_no, stage;              /* good_no: the last build that worked */
static char doing[100], last[360];                           /* what it is at; how the last one went */

int os_build_no(void) { return good_no; }
void os_source_changed(void) { good_no = 0; if (!going) last[0] = 0; }

/* the same lines come while a change is put in or taken back (bld_changes.c): "progress 40 the taskbar and Start".  l 0: that has ended */
static char other[300];
void os_other(const char *what, const char *l)
{
    if (!l) other[0] = 0;
    else if (!strncmp(l, "progress ", 9)) {
        char *t;
        long n = kstrtol(l + 9, &t, 10);
        while (*t == ' ') t++;
        ksnprintf(other, sizeof other, "%s: %ld%%%s%.200s", what, KCLAMP(n, 0L, 100L), *t ? ", " : "", t);
    }
    view_dirty = 1;
}

static int parts_done(void) { int n = 0; for (int i = 0; i < nparts; i++) n += part[i].built != KB_NOT; return n; }

int os_build_at(char *o, int cap)
{
    if (!going) { strlcpy(o, other[0] ? other : last, (size_t)cap); return other[0] != 0; }
    if (stage == 1) strlcpy(o, "Looking what has to be built", (size_t)cap);
    else if (stage == 3) strlcpy(o, "Holding it against the running DeviOS", (size_t)cap);
    else if (pct) ksnprintf(o, (size_t)cap, "Building: %d%%%s%s", pct, doing[0] ? ", " : "", doing);
    else ksnprintf(o, (size_t)cap, "Building: %d of %d part%s done", parts_done(), nparts, nparts == 1 ? "" : "s");
    return 1;
}

/* ------------------------------------------------------------ the end: one line for the owner, the rest for the model */
static void news(char *o, size_t cap)                        /* "the taskbar and Start, the sound" */
{
    int n = 0;
    o[0] = 0;
    for (int i = 0; i < nparts; i++) if (part[i].built == KB_NEW) { strlcat(o, n++ ? ", " : "", cap); strlcat(o, part[i].plain, cap); }
    if (!n) strlcpy(o, "nothing is different from DeviOS yet", cap);
}

static void for_model(struct look *k, int ok)
{
    char t[300];
    int win = 0;
    kit_lines(&k->res, out.p);
    if (tried.n) sb_put(&k->res, tried.p, tried.n);
    if (!ok) { sb_put(&k->res, nerr ? "Mend the errors and build again. Read the lines around each before you change them." : "It did not work. If you cannot mend it, tell the owner so in plain words.", -1); return; }
    news(t, sizeof t);
    sb_fmt(&k->res, "Build %d works. Different from DeviOS now: %s.\n", good_no, t);
    for (int i = 0; i < nparts; i++) win |= part[i].built == KB_NEW && part[i].kind == OWN_PROGRAM;
    sb_put(&k->res, win ? "Nothing of it runs yet. Try a program that has a window with look_at_program, then call offer_change." : "Nothing of it runs yet. When it does what the owner asked for, call offer_change.", -1);
}

static void over(int ok)
{
    struct msg *m = by_model ? talk_tool() : 0;
    char t[300];
    stage = 0;
    news(t, sizeof t);
    if (ok) ksnprintf(last, sizeof last, "Build %d works: %s", good_no, t);
    else ksnprintf(last, sizeof last, nerr == 1 ? "%d error" : nerr ? "%d errors" : "The build did not work", nerr);
    klog(KLOG_INFO, "dv-builder: DeviOS build %d %s, %d errors", good_no, ok ? "ok" : "failed", nerr);
    mend_later(ok ? 0 : "The build of DeviOS does not work. Mend it.", "What the compiler said", &out);
    proj_refresh(0);
    os_refresh();
    if (by_model && !m) return;                              /* Stop came first */
    if (!m && !proj_os()) { view_say(last); return; }        /* the owner looks at another project meanwhile */
    if (!m) m = line_add("What was built", "%s", "");
    set_text(m, "%s%s", last, by_model && nerr ? ", mending" : "");
    show(m->lk, "What was built", out.p, out.n);
    if (tried.n) sb_put(&m->lk->show, tried.p, tried.n);
    if (!by_model) return;
    for_model(m->lk, ok);
    talk_tool_done();
}

/* ------------------------------------------------------------ the three steps */
static struct answer *ask(int type, struct kp_w *w, void (*end)(struct answer *a), int at)
{
    struct answer *a = by_model ? ask_tool(type, w, end) : ask_keeper(type, w, end);
    if (a) { a->mine = &going; stage = at; }
    view_dirty = 1;
    return going = a;
}

static void try_ended(struct answer *a)
{
    sb_put(&tried, a->lines.p ? a->lines.p : "", a->lines.n);
    if (a->rc && !tried.n) sb_fmt(&tried, "try: %s\n", a->why);
    over(1);
}

static struct part *part_of(const char *path, size_t n)
{
    for (int i = 0; i < nparts; i++) if (strlen(part[i].path) == n && !strncmp(part[i].path, path, n)) return &part[i];
    return 0;
}

/* "progress PCT TEXT", "part PATH same|new|failed WHY", "error FILE:LINE: ...", "result ..."; the rest goes along as it is */
static void line(struct answer *a, const char *l)
{
    (void)a;
    view_dirty = 1;
    if (!strncmp(l, "progress ", 9)) {
        char *t;
        pct = (int)KCLAMP(kstrtol(l + 9, &t, 10), 0L, 100L);
        while (*t == ' ') t++;
        strlcpy(doing, t, sizeof doing);
        return;
    }
    if (!strncmp(l, "error ", 6)) nerr++;
    if (!strncmp(l, "part ", 5)) {
        const char *z = strchr(l + 5, ' ');
        struct part *p = z ? part_of(l + 5, (size_t)(z - l - 5)) : 0;
        if (p) p->built = !strncmp(z + 1, "same", 4) ? KB_SAME : !strncmp(z + 1, "new", 3) ? KB_NEW : KB_FAILED;
    }
    if (out.n < 48 * 1024) sb_fmt(&out, "%s\n", l);
    if (by_model) steps_tail(l);
}

static void build_ended(struct answer *a)
{
    struct kp_w w = { 0 };
    char no[16];
    int kernel = 0;
    if (a->rc && !out.n) sb_fmt(&out, "result failed %s\n", a->why[0] ? a->why : "it did not say why");
    if (a->rc) { over(0); return; }
    good_no = (int)a->more;
    for (int i = 0; i < nparts; i++) kernel |= part[i].built == KB_NEW && part[i].kind != OWN_PROGRAM;
    ksnprintf(no, sizeof no, "%d", good_no);
    kp_u(&w, KK_TRY);
    kp_t(&w, no, -1);
    kp_u(&w, 0);
    if (!kernel) kmfree(w.p);
    else if (ask(W_KIT, &w, try_ended, 3)) return;
    over(1);
}

static void parts_came(struct answer *a, struct kp_msg *m)
{
    struct kp_r r = kp_fields(m);
    (void)a;
    if (m->type != K_PARTS) return;
    int n = (int)kp_gu(&r);
    for (nparts = 0; nparts < n && nparts < (int)KARRAY_SIZE(part) && !r.bad; nparts++) {
        struct part *p = &part[nparts];
        strlcpy(p->path, kp_gt(&r, 400, 0), sizeof p->path);
        strlcpy(p->plain, kp_gt(&r, 400, 0), sizeof p->plain);
        char *more = strstr(p->plain, ": ");                 /* "DeviBuilder: makes apps on this computer with you": the first word is enough here */
        if (more) *more = 0;
        p->kind = (int)kp_gu(&r);
        p->flags = (int)kp_gu(&r);
        p->built = (int)kp_gu(&r);
    }
}

static void parts_ended(struct answer *a)
{
    struct kp_w w = { 0 };
    if (a->rc) { sb_fmt(&out, "result failed %s\n", a->why); over(0); return; }
    for (int i = 0; i < nparts; i++) part[i].built = KB_NOT;
    kp_u(&w, KK_BUILD);
    kp_t(&w, "", 0);
    kp_u(&w, 0);
    if (!ask(W_KIT, &w, build_ended, 2)) { sb_put(&out, "result failed the keeper takes no more questions now\n", -1); over(0); return; }
    going->line = line;
}

static int start(int model)
{
    struct kp_w w = { 0 };
    if (going) return -EBUSY;
    sb_free(&out);
    sb_free(&tried);
    by_model = model;
    nerr = pct = nparts = 0;
    doing[0] = last[0] = 0;
    kp_t(&w, "", 0);
    if (!ask(W_PARTS, &w, parts_ended, 1)) return -EAGAIN;
    going->part = parts_came;
    return 0;
}

/* ------------------------------------------------------------ who asks for it */
int os_build(struct msg *m)
{
    set_text(m, "Building DeviOS's parts");
    int r = start(1);
    return !r ? 1 : tool_no(m, "It is being built already", r == -EBUSY ? "A build is going on already: try again in a moment." : "The keeper takes no more questions now: try again in a moment.");
}

void os_build_owner(void) { if (start(0)) view_say("It is being built already."); }
void os_build_stop(void) { if (going) { drop_answer(going); stage = 0; strlcpy(last, "Building stopped", sizeof last); view_dirty = 1; } }

int os_look(struct msg *m)                                   /* look_at_program: 0 it can be looked at, 1: not, and the call says why */
{
    struct sb p = { 0 }, l = { 0 };
    int hit = 0;
    arg_text(m->lk, "program", &p);
    for (int i = 0; i < nparts; i++) if (part[i].kind == OWN_PROGRAM && part[i].built != KB_FAILED) {
        hit |= p.n && !strcmp(p.p, part[i].path);
        sb_fmt(&l, " %s (%s)", part[i].path, part[i].plain);
    }
    if (!hit) {
        char t[400];
        ksnprintf(t, sizeof t, !good_no ? "There is no build that works yet: call build first." : !l.n ? "No program is different, so there is no window to look at." :
                  "\"program\" is one of the parts that were built:%.300s", l.p ? l.p : "");
        tool_no(m, "Did not look at it", t);
    }
    sb_free(&p);
    sb_free(&l);
    return !hit;
}

/* what the changed parts mean for the owner, for the window of a change */
void os_parts(struct sb *o)
{
    static const char *const b[] = { "not built yet", "the same as DeviOS's", "different", "does not build" };
    for (int i = 0; i < nparts; i++)
        sb_fmt(o, "%s: %s%s%s%s\n", part[i].plain, b[KCLAMP(part[i].built, 0, 3)], part[i].kind == OWN_ADDON ? ", an add-on of the kernel" : part[i].kind == OWN_CORE ? ", the kernel's core" : part[i].kind == OWN_BOOT ? ", the very first start: is never put in" : "",
               part[i].flags & OWN_F_RESTART ? ", needs a restart" : "", part[i].flags & OWN_F_PROTECTS ? ", protects this computer" : "");
}

void osbuild_vars(varfn v) { SV(part); SV(nparts); SV(going); SV(out); SV(tried); SV(nerr); SV(by_model); SV(pct); SV(good_no); SV(stage); SV(doing); SV(last); }                 /* what is each session's own (bld_sess.c) */
