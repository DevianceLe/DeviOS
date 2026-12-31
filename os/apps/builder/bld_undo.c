/* bld_undo.c -- /undo and /redo (builder.h).  Every file a call wrote in this talk is noted here with what stood in it before and after.  /undo
 * takes the last request back: its messages go out of the talk (its words back into the input), and each file it wrote gets its old text again,
 * the newest first; a file it made is taken away (W_DELETE).  /redo puts both back.  All of it in memory, for the talk that is open: another
 * session, /new or /compact forget it.  Each write goes through the keeper as any other, in the open project only. */
#include "builder.h"

struct fch { char file[200]; struct sb was, is; int there, turn; };
#define LOG_MAX 64
#define LEVELS 8
static struct fch lg[LOG_MAX];
static int nlg;
static char lg_talk[64];
static struct level { struct msg *m; int nm; struct fch *c; int nc; } lv[LEVELS];
static int nlv;
static struct fch pw;                                      /* the write that is asked for now */
static int waiting;

static void fch_free(struct fch *c) { sb_free(&c->was); sb_free(&c->is); }
static void level_free(struct level *L)
{
    talk_free(L->m, L->nm);
    kmfree(L->m);
    for (int i = 0; i < L->nc; i++) fch_free(&L->c[i]);
    kmfree(L->c);
    memset(L, 0, sizeof *L);
}
static void redo_forget(void) { while (nlv) level_free(&lv[--nlv]); }
void undo_forget(void)
{
    for (int i = 0; i < nlg; i++) fch_free(&lg[i]);
    nlg = 0;
    redo_forget();
    fch_free(&pw);
    waiting = 0;
    strlcpy(lg_talk, talk_file, sizeof lg_talk);
}
static void same_talk(void) { if (strcmp(lg_talk, talk_file)) undo_forget(); }
void undo_new_question(void) { same_talk(); redo_forget(); }

void undo_before(const char *file, const char *was, int wn, int there, const char *is, int in)
{
    same_talk();
    fch_free(&pw);
    memset(&pw, 0, sizeof pw);
    strlcpy(pw.file, file, sizeof pw.file);
    if (there) sb_put(&pw.was, was ? was : "", wn);
    sb_put(&pw.is, is ? is : "", in);
    pw.there = there;
    waiting = 1;
}

static int last_question(void) { int q = nmsg - 1; while (q >= 0 && msgs[q].who != W_YOU) q--; return q; }

void undo_after(int ok)
{
    if (!waiting) return;
    waiting = 0;
    if (!ok || pw.was.bad || pw.is.bad) { fch_free(&pw); return; }
    if (nlg == LOG_MAX) { fch_free(&lg[0]); memmove(lg, lg + 1, sizeof lg[0] * (LOG_MAX - 1)); nlg--; }
    pw.turn = last_question();
    lg[nlg++] = pw;
    memset(&pw, 0, sizeof pw);
}

/* ------------------------------------------------------------ putting files back */
static int puts_left, puts_bad;
static char put_why[200];
static void put_ended(struct answer *a)
{
    if (a->rc && a->rc != -ENOSYS) { puts_bad++; strlcpy(put_why, a->why[0] ? a->why : "it could not be written", sizeof put_why); }
    else if (a->rc) { puts_bad++; strlcpy(put_why, "this DeviBuilder's keeper cannot take files away yet", sizeof put_why); }
    if (--puts_left) return;
    if (puts_bad) {
        char t[300];
        ksnprintf(t, sizeof t, "%d file%s could not be put back: %s.", puts_bad, puts_bad == 1 ? "" : "s", put_why);
        view_say(t);
    }
    if (proj_os()) os_source_changed();
    proj_refresh(0);
}
static void put(const char *file, const struct sb *text)    /* text 0: the file goes */
{
    struct kp_w w = { 0 };
    kp_t(&w, file, -1);
    if (text) kp_t(&w, text->p ? text->p : "", text->n);
    if (text && !text->n) { puts_bad++; strlcpy(put_why, "an empty file cannot be written", sizeof put_why); return; }
    if (ask_keeper(text ? W_WRITE : W_DELETE, &w, put_ended)) puts_left++;
    else { puts_bad++; strlcpy(put_why, "the keeper takes no more questions now", sizeof put_why); }
}

static int busy(void)
{
    if (!talk_busy && !card_on()) return 0;                 /* files still on their way back: the keeper does its writes in order */
    view_say("Wait until the answer is complete, or stop it with Esc twice.");
    return 1;
}

void undo_last(void)
{
    int q, nc = 0, k = 0;
    if (busy()) return;
    same_talk();
    if ((q = last_question()) < 0) { view_say("There is nothing to undo."); return; }
    if (nlv == LEVELS) { view_say("Undo goes back 8 requests at most."); return; }
    struct level *L = &lv[nlv];
    for (int i = 0; i < nlg; i++) nc += lg[i].turn >= q;
    L->m = kmalloc(sizeof msgs[0] * (size_t)(nmsg - q));
    L->c = nc ? kzalloc(sizeof *L->c * (size_t)nc) : 0;
    if (!L->m || (nc && !L->c)) { kmfree(L->m); kmfree(L->c); memset(L, 0, sizeof *L); view_say("There is not enough memory for that."); return; }
    for (int i = 0; i < nlg; i++) {                          /* its writes leave the log, in their order */
        if (lg[i].turn >= q) L->c[k++] = lg[i];
        else lg[i - k] = lg[i];
    }
    nlg -= k;
    L->nc = nc;
    L->nm = talk_take(q, L->m, nmsg - q);
    nlv++;
    sb_free(&in);                                            /* the owner's words, to change and send again */
    sb_put(&in, L->m[0].t.p ? L->m[0].t.p : "", L->m[0].t.n);
    in_car = in_sel = in.n;
    puts_bad = 0;
    for (int i = nc - 1; i >= 0; i--) put(L->c[i].file, L->c[i].there ? &L->c[i].was : 0);
    char t[200];
    if (nc) ksnprintf(t, sizeof t, "Undone: the last request, and %d change%s of files. /redo brings it back.", nc, nc == 1 ? "" : "s");
    else strlcpy(t, "Undone: the last request (it changed no files). /redo brings it back.", sizeof t);
    view_say(t);
    talk_save(0);
    view_bottom();
    klog(KLOG_INFO, "dv-builder: undo, %d messages, %d writes", L->nm, nc);
}

void undo_redo(void)
{
    if (busy()) return;
    same_talk();
    if (!nlv) { view_say("There is nothing to redo."); return; }
    struct level *L = &lv[--nlv];
    int q = nmsg;
    talk_give(L->m, L->nm);
    puts_bad = 0;
    for (int i = 0; i < L->nc; i++) {
        put(L->c[i].file, &L->c[i].is);
        if (nlg == LOG_MAX) { fch_free(&lg[0]); memmove(lg, lg + 1, sizeof lg[0] * (LOG_MAX - 1)); nlg--; }
        lg[nlg] = L->c[i];
        lg[nlg++].turn = q;
    }
    kmfree(L->m);
    kmfree(L->c);
    memset(L, 0, sizeof *L);
    sb_free(&in);
    in_car = in_sel = 0;
    view_say("Redone.");
    talk_save(0);
    view_bottom();
}

void undo_vars(varfn v) { SV(lg); SV(nlg); SV(lg_talk); SV(lv); SV(nlv); SV(pw); SV(waiting); SV(puts_left); SV(puts_bad); SV(put_why); }                 /* what is each session's own (bld_sess.c) */
