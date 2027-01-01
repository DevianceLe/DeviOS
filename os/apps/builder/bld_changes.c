/* bld_changes.c -- the project DeviOS (builder.h): the owner's changes of DeviOS itself.  A change has a number and a name ("Taller taskbar") and a
 * state; which there are and how each stands says the keeper (K_CHANGES, K_STATE).  Here: naming one, offering it, taking it back, bringing it
 * over after an update of DeviOS.  Whether it goes in or comes out the owner decides on the keeper's card, never this program. */
#include "builder.h"

struct change changes[OWN_MAXCHANGE];
int nchanges, change_open;

const char *change_state(const struct change *c)
{
    static const char *const t[OWN_NSTATE] = { "", "Not in yet", "Being tried", "In. Waits for your \"Keep\"", "Kept", "Given up, DeviOS is as before", "Taken back", "DeviOS got an update" };
    return t[KCLAMP(c->state, 0, OWN_NSTATE - 1)];
}

const struct change *change_find(int id)
{
    for (int i = 0; i < nchanges; i++) if (changes[i].id == id) return &changes[i];
    return 0;
}
static const char *name_of(int id) { const struct change *c = change_find(id); return c ? c->name : "all of my changes"; }

/* ------------------------------------------------------------ which there are */
static void list_came(struct answer *a, struct kp_msg *m)
{
    struct kp_r r = kp_fields(m);
    (void)a;
    if (m->type != K_CHANGES) return;
    change_open = (int)kp_gu(&r);
    int n = (int)kp_gu(&r);
    for (nchanges = 0; nchanges < n && nchanges < OWN_MAXCHANGE && !r.bad; nchanges++) {
        struct change *c = &changes[nchanges];
        c->id = (int)kp_gu(&r);
        strlcpy(c->name, kp_gt(&r, 400, 0), sizeof c->name);
        c->state = (int)kp_gu(&r);
        c->kinds = (int)kp_gu(&r);
        c->flags = (int)kp_gu(&r);
        c->base = (int)kp_gu(&r);
    }
    view_dirty = 1;
}
static void list_ended(struct answer *a) { (void)a; }

void os_refresh(void)
{
    struct answer *a = proj_find(DEVIOS) ? ask_keeper(W_CHANGES, 0, list_ended) : 0;
    if (a) a->part = list_came;
}

void os_said(struct kp_msg *m)                              /* K_STATE: one change stands differently now */
{
    struct kp_r r = kp_fields(m);
    int id = (int)kp_gu(&r), st = (int)kp_gu(&r);
    const char *t = kp_gt(&r, 1000, 0);
    for (int i = 0; i < nchanges; i++) if (changes[i].id == id) changes[i].state = st;
    klog(KLOG_INFO, "dv-builder: change %d is in state %d", id, st);
    if (*t && proj_os()) { line_add(0, "%s", t); talk_save(0); }
    else if (*t) view_say(t);
    os_refresh();
    view_dirty = 1;
}

/* ------------------------------------------------------------ "make the taskbar taller", said in any session: it is worked on in that session ("a clean
 * session not carrying over other work that may not be done").  Until then such a wish went over to one talk of the project DeviOS that held all of DeviOS's
 * work before it.  Now the session itself goes into the project DeviOS, with its talk; the change it names is its own (mine).  Two sessions on DeviOS at once
 * share its one source: the keeper has one open change at a time and builds one at a time, so each session is told which change is open now and which sessions
 * work beside it (os_now) */
static int mine;                                             /* the change this session named, 0 none */
void changes_vars(varfn v) { SV(mine); }                     /* what is each session's own (bld_sess.c) */
void os_session_ends(void) { mine = 0; }
int os_my_change(void) { return proj_os() ? mine : 0; }

int tool_devios(struct msg *m)
{
    if (proj_os()) return tool_no(m, "DeviOS is open already", "The project DeviOS is open already: name the change with name_change.");
    if (!proj_find(DEVIOS)) return tool_no(m, "DeviOS's source is not on this computer", "DeviOS's source is not on this computer. The owner gets it in Software: the package src.");
    proj_open(DEVIOS, 1);                                    /* this session, its talk along: nothing of another session's work comes in */
    set_text(m, "This is a change of DeviOS itself: this session works on it now");
    sb_put(&m->lk->res, "The project DeviOS is open in this session now, and this talk came along. Go on with the owner's wish here: name_change first, "
                        "then search_source to find the place, as the guide for DeviOS says.", -1);
    return 0;
}

/* ------------------------------------------------------------ a name before the first line is written */
static void named(struct answer *a)
{
    struct msg *m = talk_tool();
    if (!a->rc) { change_open = mine = (int)kstrtol(TEXT(a, 0), 0, 10); os_refresh(); proj_refresh(0); }
    if (!m) return;
    if (a->rc) tool_no(m, "The change could not be opened", a->why[0] ? a->why : "It did not work.");
    else {
        set_text(m, "Works on \"%.80s\"", a->name);
        sb_fmt(&m->lk->res, "Change %d, \"%s\", is open: what you write now belongs to it. Find the place with search_source.", change_open, a->name);
    }
    talk_tool_done();
}

int tool_name_change(struct msg *m)
{
    struct kp_w w = { 0 };
    struct sb name = { 0 };
    int id = (int)arg_num(m->lk, "change", 0);
    arg_text(m->lk, "name", &name);
    if (id && !change_find(id)) { sb_free(&name); return tool_no(m, "There is no such change", "There is no change with that number. Leave \"change\" out for a new one."); }
    kp_u(&w, (uint32_t)id);
    kp_t(&w, name.p ? name.p : "", name.n);
    set_text(m, "Works on \"%.80s\"", name.p ? name.p : "");
    struct answer *a = ask_tool(W_CHANGE, &w, named);
    if (a) strlcpy(a->name, id ? name_of(id) : name.p ? name.p : "", sizeof a->name);
    sb_free(&name);
    return a ? 1 : tool_no(m, "The change could not be opened", "Try again in a moment.");
}

/* ------------------------------------------------------------ putting it in: the keeper's card, then "Keep it?" */
static void at_work(struct answer *a, const char *l) { os_other(a->n == 1 ? "Taking back" : a->n == 2 ? "Bringing over" : "Putting in", l); }

static void offered(struct answer *a)
{
    struct msg *m = a->tool ? talk_tool() : 0;
    const char *w = card_ended(a);
    os_other(0, 0);
    os_refresh();
    if (!w) os_source_changed();                             /* this build is in: nothing is left to offer */
    if (a->tool && !m) return;
    if (!m) m = line_add(0, "%s", "");
    if (!w) set_text(m, "Put in: \"%.80s\"", a->name);
    else set_text(m, a->rc == -EPERM ? "%s" : "%s: \"%.80s\"", a->rc == -EPERM ? a->why : w, a->name);
    if (!a->tool) { if (w && a->rc != -EACCES && a->why[0]) view_say(a->why); talk_save(0); return; }
    sb_put(&m->lk->res, !w ? FULL ? "It is in, without a question: Full mode is on. It stays by itself when everything runs; when it breaks DeviOS goes back by itself. A changed core waits for a restart, which comes by itself when nobody uses the computer. Tell the owner in a sentence or two what is different now." :
           "The owner agreed, and it is in. They are asked whether to keep it; without an answer DeviOS goes back to what was before by itself. Tell them in a sentence what is different now." :
           a->rc == -EACCES ? "The owner said no. Nothing was put in, the source of the change stays. Ask what they want instead." :
           a->rc == -ETIMEDOUT ? "Not put in: the owner did not answer. Do not ask again unless the owner says so." : a->why[0] ? a->why : "It did not work.", -1);
    m->lk->vain = w != 0;
    talk_tool_done();
}

static int offer(const char *words_, int n, int tool)
{
    struct kp_w w = { 0 };
    kp_u(&w, (uint32_t)os_build_no());
    kp_t(&w, words_, n);
    struct answer *a = tool ? ask_tool(W_OFFER, &w, offered) : ask_keeper(W_OFFER, &w, offered);
    if (!a) return 0;
    strlcpy(a->name, name_of(change_open), sizeof a->name);
    a->line = at_work;
    ask_change(a, a->name);
    return 1;
}

int tool_offer(struct msg *m)
{
    struct sb what = { 0 };
    if (!os_build_no()) return tool_no(m, "Nothing to put in yet", "There is no build of the source as it is now: call build first.");
    arg_text(m->lk, "what", &what);
    set_text(m, "Put in \"%.80s\"", name_of(change_open));
    int r = offer(what.p ? what.p : "", KMIN(what.n, 4000), 1);
    sb_free(&what);
    return r ? 1 : tool_no(m, "It could not be offered", "Try again in a moment.");
}

void os_offer(void)
{
    if (talk_busy || card_on()) view_say("This waits for the answer that is still coming: press it again when the answer has ended, or press Stop first.");
    else if (!os_build_no()) view_say("Build it first.");
    else offer("", 0, 0);
}

/* ------------------------------------------------------------ taking back, bringing over: both merge, and the same place may have been changed twice */
static int clashes(const struct answer *a, struct sb *o)     /* the files that have both now, a line each */
{
    int n = 0;
    for (const char *l = TEXT(a, 0), *e; *l; l = *e ? e + 1 : e) {
        e = strchr(l, '\n');
        if (!e) e = l + strlen(l);
        if (e - l < 7 || strncmp(e - 6, " clash", 6)) continue;
        sb_fmt(o, "%.*s\n", (int)(e - l) - 6, l);
        n++;
    }
    return n;
}

static void merged(struct answer *a)
{
    struct msg *m = a->tool ? talk_tool() : 0;
    int back = a->n == 1;
    os_other(0, 0);
    struct sb f = { 0 };
    int n = clashes(a, &f);
    const char *w = n ? 0 : card_ended(a);
    os_refresh();
    proj_refresh(0);
    os_source_changed();
    if (a->tool && !m) { sb_free(&f); return; }
    if (!m) m = line_add("Files", "%s", "");
    if (n) set_text(m, back ? "To take \"%.60s\" back, %d file%s must be mended by hand" : "Brought over: \"%.60s\". In %d file%s both had changed the same place", a->name, n, n == 1 ? "" : "s");
    else if (w) set_text(m, "%s: %s \"%.60s\"", w, back ? "take back" : "bring over", a->name);
    else set_text(m, back ? "Taken back: \"%.60s\"" : "Brought over to the new DeviOS: \"%.60s\"", a->name);
    show(m->lk, "Files", TEXT(a, 0), a->text[0].n);
    if (n && !a->tool) mend_later(back ? "I want this change taken back, but later changes stand in the same place. Mend these files: they have the marks <<<<<<< ======= >>>>>>>." :
                                  "DeviOS got an update. Mend these files, so that my change does the same in the new DeviOS: they have the marks <<<<<<< ======= >>>>>>>.", "Files with marks", &f);
    if (!a->tool) { if (w && a->why[0] && a->rc != -EACCES) view_say(a->why); talk_save(0); sb_free(&f); return; }
    if (n) sb_fmt(&m->lk->res, "These files have places that both had changed, between the marks <<<<<<<, ======= and >>>>>>>:\n%sRead each place, write what is right there without the marks, then build and offer_change.", f.p);
    else sb_put(&m->lk->res, w ? a->why[0] ? a->why : w : back ? "Done: it is taken back." : "Done: nothing clashed. Now build, try it, and offer_change.", -1);
    m->lk->vain = w != 0;
    sb_free(&f);
    talk_tool_done();
}

static int merge(int type, int id, int tool)
{
    struct kp_w w = { 0 };
    kp_u(&w, (uint32_t)id);
    struct answer *a = tool ? ask_tool(type, &w, merged) : ask_keeper(type, &w, merged);
    if (!a) return 0;
    a->n = type == W_BACK ? 1 : 2;
    a->line = at_work;
    strlcpy(a->name, name_of(id), sizeof a->name);
    if (type == W_BACK) ask_change(a, a->name);
    return 1;
}

static void owner(int type, int id)
{
    if (talk_busy || card_on()) view_say("This waits for the answer that is still coming: press it again when the answer has ended, or press Stop first.");
    else if (!merge(type, id, 0)) view_say("One moment: there is much at work already.");
}
void os_back(int id) { owner(W_BACK, id); }
void os_bring(int id) { owner(W_BRING, id); }

static int tool_merge(struct msg *m, int type)
{
    int id = (int)arg_num(m->lk, "change", 0);
    if (id && !change_find(id)) return tool_no(m, "There is no such change", "There is no change with that number.");
    set_text(m, type == W_BACK ? "Take back: \"%.80s\"" : "Bring over: \"%.80s\"", name_of(id));
    return merge(type, id, 1) ? 1 : tool_no(m, "It did not work", "Try again in a moment.");
}
int tool_take_back(struct msg *m) { return tool_merge(m, W_BACK); }
int tool_bring(struct msg *m) { return tool_merge(m, W_BRING); }

/* ------------------------------------------------------------ how things stand, with the newest question */
void os_now(struct sb *o)
{
    char b[200];
    sb_put(o, "[DeviBuilder: the project \"devios\" is open: the source of DeviOS as it runs on this computer.", -1);
    if (!nchanges) sb_put(o, " Nothing of it was changed yet.", -1);
    else sb_put(o, " The owner's changes:", -1);
    for (int i = 0; i < nchanges; i++) sb_fmt(o, "%s %d \"%s\" (%s)", i ? "," : "", changes[i].id, changes[i].name, change_state(&changes[i]));
    if (change_open) sb_fmt(o, ". Open is change %d", change_open);
    else sb_put(o, ". No change is open: name_change comes first", -1);
    if (mine && change_open && mine != change_open)          /* another session named its change after this one: what is written now would be that one's */
        sb_fmt(o, ". This session's change is %d, but %d is open now (another session's): call name_change with change %d before you write", mine, change_open, mine);
    const char *others = sess_others_os();
    if (*others) sb_fmt(o, ". At the same time %s: DeviOS has one source, one open change and one build at a time, so a build has their changes too", others);
    for (int i = 0; i < nfiles && i < 40; i++) sb_fmt(o, "%s %s", i ? "" : ". Changed files:", files[i].name);
    os_build_at(b, sizeof b);
    sb_fmt(o, "%s%s]", b[0] ? ". " : "", b);
}
