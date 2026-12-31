/* bld_run.c -- the running app (builder.h): the model's start_app, stop_app and app_output, and the owner's Open and Close.  The keeper starts it
 * behind the fence (W_KIT, KK_RUN) and sends what it says until it ends; the question stays open that long.  What could be private has been
 * taken out of the lines before they come here. */
#include "builder.h"

#define OUT_MAX (24 * 1024)

static struct answer *app;                                   /* the app that runs: the question that is still open */
static struct sb out;                                        /* what it has said */
static char id[40], name[64];                                /* whose app it is */
static int wins, hangs, faulty, fenced, isnew, crashed, stopping;       /* a window came, it hangs, there is something to mend, the fence held something back */
static uint64_t t0, twin, tstop;
static int model_waits;                                      /* start_app waits for the first words */
static int again;                                            /* start once more when it has ended */

int app_runs(void) { return app && !strcmp(id, proj_open_id); }
int run_any(void) { return app != 0; }                      /* an app of this session runs, whichever project is open now */
static int waits(void) { return model_waits && talk_tool(); }

static struct msg *said_line(const char *fmt)                /* a line in the talk; a click shows what the app said */
{
    struct msg *m = line_add("What the app said", fmt, name);
    show(m->lk, "What the app said", out.p, out.n);
    return m;
}

static void for_model(struct sb *o)
{
    kit_lines(o, out.p);
    fence_words(o, out.p, 0);
}

static void to_mend(void)
{
    struct sb t = { 0 };
    for_model(&t);
    mend_later(hangs ? "The app hangs. Mend it." : faulty ? "The app crashed. Mend it." : "The app tried something it may not do. Mend it.", "What the app said", &t);
    sb_free(&t);
}

static void start_over(const char *line)                     /* start_app has its answer */
{
    struct msg *m = talk_tool();
    model_waits = 0;
    if (!m) return;
    set_text(m, "%s", line);
    show(m->lk, "What the app said", out.p, out.n);
    for_model(&m->lk->res);
    if (fence_none(out.p)) fence_none_words(&m->lk->res);
    else if (faulty) { round_tried(); round_word(&m->lk->res, 1); }
    else if (app) sb_put(&m->lk->res, "(the app goes on running; the owner sees it now)", -1);
    talk_tool_done();
}

static void first_start(void)                                /* a new app: what it is made of, and what it may do */
{
    char t[330] = "", f[160];
    const struct proj *p = proj_find(id);
    isnew = 0;
    for (int i = 0; i < nfiles && i < 16; i++) if (strcmp(files[i].name, "app.conf")) { strlcat(t, *t ? ", " : "", sizeof t); strlcat(t, files[i].name, sizeof t); }
    ksnprintf(f, sizeof f, "%s/started-%s", P.dir, id);
    vfs_write_all(f, "", 0);
    line_add(0, "%s runs for the first time. It is made of %s, at the left", name, t);
    if (p && p->out) line_add(0, "It runs outside the fence, as you chose: it can do whatever your account can");
    else line_add(0, "A fence is around it: it has its window, sound and its own folder%s, nothing else of this computer", p && p->net ? ", the internet" : "");
}

static void line(struct answer *a, const char *l)
{
    (void)a;
    if (out.n > 2 * OUT_MAX) { memmove(out.p, out.p + out.n - OUT_MAX, OUT_MAX + 1); out.n = OUT_MAX; }     /* its last words count */
    sb_fmt(&out, "%s\n", l);
    if (!strncmp(l, "window ", 7) && !wins) { wins = 1; twin = clock_ms(); }
    else if (!strncmp(l, "crash ", 6)) crashed = 1;
    else if (!strncmp(l, "warning busy", 12)) {              /* it may come again and again: one line */
        int first = !hangs;
        hangs = faulty = 1;
        to_mend();
        if (waits()) start_over("Started, but it hangs");
        else if (first) said_line("%s hangs");
    } else if (!strncmp(l, "fence refused ", 14) && !fenced) {       /* one line for each start, whatever it tries */
        const struct proj *p = proj_find(id);
        int net = !strncmp(l + 14, "internet", 8) && !(p && p->net);
        fenced = net ? 1 : 2;
        if (!net) to_mend();
        said_line(net ? "%s wanted to use the internet. You have not allowed it: \"Internet\" at the left" : "%s tried something an app may not do. It was held back");
    }
}

static int start(void);
static void ended(struct answer *a)
{
    int bad = out.p && (strstr(out.p, "\nended crash") || strstr(out.p, "\nended failed") || strstr(out.p, "result failed"));
    const char *none;
    char t[320];
    if (!out.n && a->rc) { sb_fmt(&out, "result failed %s\n", a->why[0] ? a->why : "it could not be started"); bad = 1; }
    none = fence_none(out.p);
    klog(KLOG_INFO, "dv-builder: the app ended (%s)", bad ? "badly" : "well");
    if (again) { again = 0; if (!start()) return; }
    if (bad && !stopping && !none) { faulty = 1; to_mend(); }
    if (none) strlcpy(t, none, sizeof t);
    else ksnprintf(t, sizeof t, !bad ? "%s ended" : crashed ? "%s crashed" : "%s ended with an error", name);      /* why: behind the line */
    if (waits()) start_over(t);
    else if (bad && !stopping) { struct msg *m = line_add("What the app said", "%s", t); show(m->lk, "What the app said", out.p, out.n); talk_save(0); }
    view_dirty = 1;
}

static int start(void)
{
    struct kp_w w = { 0 };
    struct vfs_stat st;
    char f[160];
    sb_free(&out);
    crashed = wins = hangs = faulty = fenced = stopping = 0;
    mend_later(0, 0, 0);
    t0 = clock_ms();
    kp_u(&w, KK_RUN);
    kp_t(&w, "", 0);
    kp_u(&w, 0);
    if (!(app = ask_keeper(W_KIT, &w, ended))) return -EAGAIN;
    app->line = line;
    app->mine = &app;
    ksnprintf(f, sizeof f, "%s/started-%s", P.dir, id);
    isnew = vfs_stat(f, &st) != 0;
    klog(KLOG_INFO, "dv-builder: the app starts");
    return 0;
}

static int run_open(void)                                    /* the open project's app, instead of the one that runs */
{
    const struct proj *p = proj_cur();
    if (!p) return -ENOENT;
    int runs = app != 0;
    if (runs) { stop_app(); again = 1; }
    strlcpy(id, p->id, sizeof id);
    strlcpy(name, p->name, sizeof name);
    return runs ? 0 : start();
}

void start_owner(void)
{
    if (talk_busy) { view_say("The model is at work here. Wait for it, or press Stop."); return; }
    if (run_open()) view_say("The app could not be started.");
}

/* W_DROP ends the app; K_END with -ECANCELED comes when it is gone, so the question stays on the list until then */
void stop_app(void)
{
    again = 0;
    faulty = 0;
    if (!app || stopping) return;
    stopping = 1;
    tstop = clock_ms();
    end_answer(app);
}

int tool_start(struct msg *m)
{
    const struct proj *p = proj_cur();
    if (!p->build) { set_text(m, "%s was not started", p->name); call_no(m->lk, "There is no build that works yet: call build first."); return 0; }
    set_text(m, "Starting %s", p->name);
    model_waits = 1;
    if (!run_open()) return 1;
    model_waits = 0;
    return tool_no(m, "The app was not started", "The app could not be started.");
}

int tool_stop(struct msg *m)
{
    int on = app_runs();
    set_text(m, on ? "Stopped %s" : "%s does not run", proj_cur()->name);
    sb_put(&m->lk->res, on ? "Stopped." : "It does not run.", -1);
    m->lk->vain = !on;
    if (on) stop_app();
    return 0;
}

int tool_output(struct msg *m)
{
    int own = !strcmp(id, proj_open_id);
    set_text(m, "Looked at what %s said", proj_cur()->name);
    if (own && out.n) for_model(&m->lk->res);
    else call_no(m->lk, "(nothing: it was not started)");
    if (own) show(m->lk, "What the app said", out.p, out.n);
    return 0;
}

void run_stop(void)                                          /* Stop: the model does not wait any more; the app stays */
{
    struct msg *m = model_waits ? talk_tool() : 0;
    if (m) set_text(m, "Started %s", name);
    model_waits = 0;
}

void run_tick(void)
{
    uint64_t t = clock_ms();
    char l[100];
    if (!app) return;
    if (isnew && !stopping && (wins || t - t0 > 1000) && out.p && strstr(out.p, "started pid=")) first_start();
    if (!waits() || again || stopping || !((wins && t - twin > 1200) || t - t0 > 8000)) return;
    ksnprintf(l, sizeof l, "Started %s", name);
    start_over(l);
}

void run_vars(varfn v) { SV(app); SV(out); SV(id); SV(name); SV(wins); SV(hangs); SV(faulty); SV(fenced); SV(isnew); SV(crashed); SV(stopping); SV(t0); SV(twin); SV(tstop); SV(model_waits); SV(again); }                 /* what is each session's own (bld_sess.c) */
