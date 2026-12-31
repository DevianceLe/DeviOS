/* bld_build.c -- building the open app (builder.h): the model's `build`, `go_back` and `kit_lookup`, and the owner's buttons for the same.
 * The keeper runs /usr/bin/appkit behind the fence and sends its lines.  The project DeviOS is built in bld_osbuild.c. */
#include "builder.h"

#define OUT_MAX (24 * 1024)                                  /* of a build, for the model */

static struct answer *going;                                 /* the build that goes on */
static struct sb out;                                        /* what the compiler has said */
static int nerr, fails;                                      /* errors of this build; builds in a row that failed */
static int waits;                                            /* for the fence, right after an update */
static const char wait_words[] = "Waiting a moment: the fence around apps was just renewed";

/* ------------------------------------------------------------ "Let it be mended": the last bad end goes to the model */
static struct { char q[200], name[60]; struct sb text; } bad;
void mend_later(const char *question, const char *name, const struct sb *text)
{
    sb_free(&bad.text);
    bad.q[0] = 0;
    if (!question) return;
    strlcpy(bad.q, question, sizeof bad.q);
    strlcpy(bad.name, name, sizeof bad.name);
    sb_put(&bad.text, text->p ? text->p : "", text->n);
}
int mend_ready(void) { return bad.q[0] && !talk_busy && !card_on(); }

void mend(void)                                              /* the owner's click */
{
    struct att *a = pend_add(bad.name);
    char q[200];
    if (!a) { view_say("Four things at a time are the most. Send these first, or take one away."); return; }
    a->kind = A_TEXT;
    a->data = bad.text;
    memset(&bad.text, 0, sizeof bad.text);
    strlcpy(q, bad.q, sizeof q);
    bad.q[0] = 0;
    talk_send(q, (int)strlen(q));
}

/* ------------------------------------------------------------ the build */
static void line(struct answer *a, const char *l)
{
    if (!strncmp(l, "note the fence around apps", 26)) {     /* right after an update: up to a minute and a half */
        waits = 1;
        if (a->tool) view_dirty = 1; else view_say(wait_words);
        return;
    }
    if (!strncmp(l, "error ", 6)) nerr++;
    if (out.n < OUT_MAX) sb_fmt(&out, "%s\n", l);
    if (a->tool) steps_tail(l);
}

static int tests_said(int *failed)                           /* "tests ok=N failed=M" of appkit (ak_test.c, tests.txt): N + M, 0 none */
{
    const char *t = out.p ? strstr(out.p, "\ntests ok=") : 0;
    char *e;
    if (!t) return 0;
    long ok = kstrtol(t + 10, &e, 10);
    *failed = strncmp(e, " failed=", 8) ? 0 : (int)kstrtol(e + 8, 0, 10);
    return (int)ok + *failed;
}
/* what the model reads after a build, behind the compiler's lines */
static void for_model(struct look *k, int ok, const char *none)
{
    kit_lines(&k->res, out.p);
    fence_words(&k->res, out.p, 1);
    if (none) fence_none_words(&k->res);
    else if (fails >= 6) sb_put(&k->res, "This is the sixth build in a row that failed. Do not try again now: tell the owner in plain words what does not work.", -1);
    else if (ok) {
        int failed = 0;
        round_built();
        if (tests_said(&failed) && failed) sb_put(&k->res, "A saved test of tests.txt failed (the lines \"test N failed\" say why): mend the app, then build again. ", -1);
        sb_put(&k->res, "It is not tried yet: call look_at_app with the steps the owner would do first.", -1);
    }
}

static int told_ok, told_tool;                               /* the end, until the list of projects is here with the new version */
static void told(void)
{
    const struct proj *p = proj_cur();
    const char *none = fence_none(out.p);
    struct msg *m = told_tool ? talk_tool() : 0;
    int failed = 0, tests = tests_said(&failed);
    if (told_tool && !m) return;                             /* Stop came first */
    if (!m) m = line_add("What the compiler said", "%s", "");
    if (told_ok && tests) set_text(m, "Built %.60s, version %d; tests: %d of %d passed", p ? p->name : "", p ? p->build : 0, tests - failed, tests);
    else if (told_ok) set_text(m, "Built %.60s, version %d", p ? p->name : "", p ? p->build : 0);
    else if (none) set_text(m, "%s", none);
    else if (nerr) set_text(m, "%d error%s%s", nerr, nerr == 1 ? "" : "s", told_tool ? ", mending" : "");
    else set_text(m, "The build did not work");
    show(m->lk, "What the compiler said", out.p, out.n);
    if (!told_tool) return;
    for_model(m->lk, told_ok, none);
    talk_tool_done();
}

static void ended(struct answer *a)
{
    told_ok = out.p && strstr(out.p, "result ok") && !a->rc;
    told_tool = a->tool;
    if (!out.n) sb_fmt(&out, "result failed %s\n", a->why[0] ? a->why : "it did not say why");
    fails = told_ok ? 0 : fails + 1;
    mend_later(told_ok || fence_none(out.p) ? 0 : "The build does not work. Mend it.", "What the compiler said", &out);
    klog(KLOG_INFO, "dv-builder: build %s, %d errors", told_ok ? "ok" : "failed", nerr);
    proj_refresh(told);
}

static int start(int tool)                                   /* 0: it goes on */
{
    struct kp_w w = { 0 };
    if (going) return -EBUSY;
    sb_free(&out);
    nerr = waits = 0;
    kp_u(&w, KK_BUILD);
    kp_t(&w, "", 0);
    kp_u(&w, 0);
    going = tool ? ask_tool(W_KIT, &w, ended) : ask_keeper(W_KIT, &w, ended);
    if (!going) return -EAGAIN;
    going->line = line;
    going->mine = &going;
    return 0;
}

int tool_build(struct msg *m)
{
    if (proj_os()) return os_build(m);
    if (going) return tool_no(m, "It is being built already", "A build is going on already: try again in a moment.");
    if (round_over()) {
        round_word(&m->lk->res, 1);
        m->lk->vain = 1;
        set_text(m, "Three rounds of mending are enough for now");
        return 0;
    }
    set_text(m, "Building");
    return start(1) ? tool_no(m, "It could not be built now", "The keeper takes no more questions now: try again in a moment.") : 1;
}

void build_owner(void)
{
    if (!proj_cur()) return;
    if (talk_busy) { view_say("The model is at work here. Wait for it, or press Stop."); return; }
    if (proj_os()) { os_build_owner(); return; }
    if (start(0)) view_say("It is being built already.");
}

void build_new_question(void) { fails = 0; }
const char *build_waits(void) { return waits && talk_tool() ? wait_words : 0; }

/* ------------------------------------------------------------ an earlier build */
static struct answer *ask_back(int build, int tool, void (*end)(struct answer *a))
{
    struct kp_w w = { 0 };
    char no[16] = "";
    if (build > 0) ksnprintf(no, sizeof no, "%d", build);
    kp_u(&w, KK_BACK);
    kp_t(&w, no, -1);
    kp_u(&w, 0);
    return tool ? ask_tool(W_KIT, &w, end) : ask_keeper(W_KIT, &w, end);
}

static void back_told(void)                                  /* the list is here: which version it is now */
{
    struct msg *m = talk_tool();
    int v = proj_cur() ? proj_cur()->build : 0;
    if (!m) return;
    sb_fmt(&m->lk->res, "The sources and the program are those of build %d again. Read the files before you change them.", v);
    set_text(m, "Back at version %d", v);
    talk_tool_done();
}

static void back_ended(struct answer *a)
{
    struct msg *m = talk_tool();
    if (!a->rc) { proj_refresh(back_told); return; }
    if (!m) return;
    tool_no(m, "Could not go back", a->why[0] ? a->why : "There is no such build.");
    talk_tool_done();
}

int tool_back(struct msg *m)
{
    set_text(m, "Going back");
    return ask_back((int)arg_num(m->lk, "build", 0), 1, back_ended) ? 1 : tool_no(m, "Could not go back", "Try again in a moment.");
}

static void owner_back_told(void) { line_add(0, "Now at version %d, sources and program", proj_cur() ? proj_cur()->build : 0); talk_save(0); }
static void owner_back(struct answer *a)
{
    char t[600];
    if (!a->rc) { proj_refresh(owner_back_told); return; }
    ksnprintf(t, sizeof t, "It did not work: %s", a->why);
    view_say(t);
}

void back_owner(int build)
{
    if (talk_busy) { view_say("The model is at work here. Wait for it, or press Stop."); return; }
    ask_back(build, 0, owner_back);
}

/* ------------------------------------------------------------ what the kit has: functions, constants, whole examples */
static void kit_ended(struct answer *a)
{
    struct msg *m = talk_tool();
    if (!m) return;
    const struct sb *o = a->lines.n ? &a->lines : &a->text[0];
    const char *t = o->p ? o->p : "";
    sb_put(&m->lk->res, o->n ? t : a->why, -1);
    m->lk->vain = !o->n || strstr(t, "result ok found=0") || strstr(t, "result failed");
    show(m->lk, "What the kit has", t, o->n);
    talk_tool_done();
}

int tool_kit(struct msg *m)
{
    struct kp_w w = { 0 };
    struct sb word = { 0 };
    arg_text(m->lk, "word", &word);
    set_text(m, "Looked up \"%.40s\" in the kit", word.p ? word.p : "");
    kp_u(&w, KK_LOOKUP);
    kp_t(&w, word.p ? word.p : "", word.n);
    kp_u(&w, 0);
    sb_free(&word);
    return ask_tool(W_KIT, &w, kit_ended) ? 1 : tool_no(m, "Did not look it up", "Try again in a moment.");
}

void build_vars(varfn v) { SV(going); SV(out); SV(nerr); SV(fails); SV(waits); SV(bad); SV(told_ok); SV(told_tool); }                 /* what is each session's own (bld_sess.c) */
