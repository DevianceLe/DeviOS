/* bld_cmds.c -- the commands (builder.h): what "/" and Ctrl+P offer (chatprog.cmds, .cmd), and the lists they open: the sessions and the models.
 * A session is a talk: each project has the one that is open, and a talk that is put aside goes as old-<its file>-<time>.state beside it, where
 * /sessions finds it again.  /new opens a clean session (no project, an empty talk: bld_sess.c), /fork one on the same project with a copy of the
 * talk, /delete-project asks the keeper to delete a project (bld_proj.c).  Nothing here is a right of its own: Full mode, the fence and deleting a
 * project open the keeper's cards, as the buttons at the side do. */
#include "builder.h"

enum { C_NEW = 1, C_SESSIONS, C_UNDO, C_REDO, C_COMPACT, C_MODELS, C_AGENT, C_THINK, C_FULL, C_FENCE, C_HISTORY, C_VERSIONS, C_NEWAPP, C_HELP,
       C_TALK, C_OLD, C_MODEL, C_LOOK, C_LOOKSET, C_FORK, C_DELETE, C_DELPROJ };
static const struct { const char *key, *label; int id, icon; } cmds[] = {
    { "new", "New session: no project, an empty talk", C_NEW, VI_PLUS }, { "sessions", "Sessions", C_SESSIONS, VI_CLOCK },
    { "fork", "Fork: a new session on this project with a copy of the talk", C_FORK, VI_COPY },
    { "undo", "Undo the last request and its file changes", C_UNDO, VI_UNDO }, { "redo", "Redo what /undo took back", C_REDO, VI_REDO },
    { "compact", "Sum up the talk, to free the context", C_COMPACT, VI_LIST }, { "models", "Pick the model", C_MODELS, VI_CHIP },
    { "agent", "Switch Build and Plan", C_AGENT, VI_CHEV_R }, { "thinking", "Show or hide what it thinks", C_THINK, VI_SPARK },
    { "newapp", "New app", C_NEWAPP, VI_APP },               { "full", "Full mode (the keeper asks you)", C_FULL, VI_BOLT },
    { "fence", "Run DeviBuilder outside the fence (the keeper asks you)", C_FENCE, VI_SHIELD },
    { "history", "What DeviBuilder did", C_HISTORY, VI_READ }, { "versions", "Versions of DeviBuilder", C_VERSIONS, VI_FOLDER },
    { "delete-project", "Delete a project (the keeper asks you)", C_DELETE, VI_CROSS },
    { "look", "Look: Window or Terminal", C_LOOK, VI_SCREEN }, { "help", "Commands and keys", C_HELP, VI_CHAT },
};

int cmds_list(struct pick *out, int max)
{
    int n = 0;
    if (win_chat) return 0;                                  /* the Help chat has no commands */
    for (int i = 0; i < (int)KARRAY_SIZE(cmds) && n < max; i++) {
        struct pick *p = &out[n++];
        memset(p, 0, sizeof *p);
        strlcpy(p->label, cmds[i].label, sizeof p->label);
        strlcpy(p->key, cmds[i].key, sizeof p->key);
        p->id = cmds[i].id;
        p->icon = cmds[i].icon;
        if (p->id == C_AGENT) strlcpy(p->hint, "tab", sizeof p->hint);
        if (p->id == C_LOOK) strlcpy(p->hint, view_look == LOOK_WINDOW ? "Window now" : "Terminal now", sizeof p->hint);
    }
    return n;
}

void cmds_do(const char *key)
{
    for (int i = 0; i < (int)KARRAY_SIZE(cmds); i++) if (!strcmp(cmds[i].key, key)) { cmds_run(cmds[i].id, 0); return; }
}

static void look(void)                                       /* /look: Window, the default, or Terminal */
{
    static struct pick l[2];
    memset(l, 0, sizeof l);
    strlcpy(l[0].label, "Window: cards, buttons, the proportional font", sizeof l[0].label);
    strlcpy(l[1].label, "Terminal: one monospace font, dark", sizeof l[1].label);
    strlcpy(l[view_look == LOOK_WINDOW ? 0 : 1].hint, "now", sizeof l[0].hint);
    l[0].id = l[1].id = C_LOOKSET;
    l[0].arg = LOOK_WINDOW;
    l[1].arg = LOOK_TERMINAL;
    l[0].icon = VI_APP;
    l[1].icon = VI_TERMINAL;
    view_pick("Look", l, 2, cmds_run);
}

/* ------------------------------------------------------------ the sessions */
static void stamp(char *o, int cap)
{
    struct clock_tm t;
    clock_localtime(clock_time(), &t);
    ksnprintf(o, (size_t)cap, "%04d%02d%02d%02d%02d%02d", t.year, t.mon, t.mday, t.hour, t.min, t.sec);
}

static void new_session(void);
void cmds_put_aside(const char *talk)                        /* TALK.state into the list of sessions, as old-BASE-TIME.state: BASE without "~N" */
{
    char from[160], to[200], s[20], base[64];
    struct vfs_stat st;
    strlcpy(base, talk, sizeof base);
    if (strchr(base, '~')) *strchr(base, '~') = 0;
    stamp(s, sizeof s);
    ksnprintf(from, sizeof from, "%s/%s.state", P.dir, talk);
    for (int i = 0; i < 100; i++) {                          /* two in the same second: the second one a second later, never over the other */
        ksnprintf(to, sizeof to, "%s/old-%s-%s.state", P.dir, base, s);
        if (vfs_stat(to, &st)) break;
        ksnprintf(s, sizeof s, "%014ld", kstrtol(s, 0, 10) + 1);
    }
    if (dv_rename(from, to)) klog(KLOG_WARN, "dv-builder: the session could not be put aside");
}
static void aside(void)                                      /* the talk here goes into the list of sessions */
{
    char f[160];
    if (!nmsg) {                                             /* nothing in it: a further session's file goes, the project's own stays */
        ksnprintf(f, sizeof f, "%s/%s.state", P.dir, talk_file);
        if (strchr(talk_file, '~')) dv_unlink(f);
        return;
    }
    talk_save(0);
    cmds_put_aside(talk_file);
    sess_refresh();
}
void cmds_aside(void) { aside(); }

void cmds_new(void) { new_session(); }
/* A new session is clean ("I don't want it working on a different project unless I said so"): Just talk, an empty talk.  Beside the
 * ones that are open while there is room; when this one has nothing in it, or eight are open, this one begins again in its place (its talk aside) */
static void new_session(void)
{
    if (win_chat) { card_drop(); aside(); undo_forget(); todo_clear(); talk_new(); return; }      /* the Help chat: its one talk begins again */
    if ((nmsg || talk_busy) && sess_count_open() < SESS_OPEN) { sess_add("", 0); return; }
    if (talk_busy) { view_say("Eight sessions are open, and this one is still answering. Close one (its \xC3\x97), or wait for this one."); return; }
    sess_renew(1);
}

/* /fork ("... Unless we forked it."): a new session beside this one, on the same project, with a copy of the talk so far.  This one stays
 * as it is.  The copy is the talk's state, read in the new session as resume() reads an old one: the messages, the summary, the to-do, the model and
 * Build or Plan.  What stays this session's alone: its /undo, the files it holds (bld_sess.c's claims), its card, its app */
static void fork_session(void)
{
    char from[200], to[200], id[40];
    char *d = 0;
    size_t n = 0;
    int was = sess_now;
    if (win_chat) return;
    if (talk_busy || card_on()) { view_say("This session is still at work. Fork it when its answer has ended, or press Esc twice to stop it first."); return; }
    if (sess_count_open() >= SESS_OPEN) { view_say("Eight sessions are open: close one first (its \xC3\x97 in the row of sessions), then fork this one."); return; }
    talk_save(0);
    strlcpy(id, proj_open_id, sizeof id);
    ksnprintf(from, sizeof from, "%s/%s.state", P.dir, talk_file);
    if (vfs_read_all(from, (void **)&d, &n, 16u << 20) || !d) { view_say("This session's talk could not be read: nothing was forked."); return; }
    if (sess_add(id, 0) < 0) { kmfree(d); return; }
    ksnprintf(to, sizeof to, "%s/%s.state", P.dir, talk_file);
    int e = vfs_write_all(to, d, n);
    kmfree(d);
    if (e) { view_say("The copy of the talk could not be written: the new session starts empty, on the same project."); return; }
    talk_reload();
    sess_fork_mark();
    talk_save(0);
    sess_refresh();
    char t[160];
    ksnprintf(t, sizeof t, "Session %d is a fork of session %d: the same project and the talk so far. From here on each goes its own way.", sess_now + 1, was + 1);
    view_say(t);
    klog(KLOG_INFO, "dv-builder: session %d is a fork of session %d (%d messages)", sess_now + 1, was + 1, nmsg);
}

static void delete_pick(void)                                /* /delete-project: which one.  DeviOS itself and Just talk are not in the list */
{
    static struct pick l[100];
    int n = 0;
    memset(l, 0, sizeof l);
    for (int i = 0; i < nproj && n < (int)KARRAY_SIZE(l); i++) {
        if (!strcmp(proj[i].id, DEVIOS)) continue;
        int o = sess_proj_open_in(proj[i].id);
        strlcpy(l[n].label, proj[i].name, sizeof l[0].label);
        if (!strcmp(proj[i].id, proj_open_id)) strlcpy(l[n].hint, "open in this session", sizeof l[0].hint);
        else if (o >= 0) ksnprintf(l[n].hint, sizeof l[0].hint, "open in session %d", o + 1);
        else strlcpy(l[n].hint, proj[i].build ? (proj[i].start ? "in Start" : "built") : "not built", sizeof l[0].hint);
        l[n].icon = VI_APP;
        l[n].id = C_DELPROJ;
        l[n++].arg = i;
    }
    if (!n) { view_say("There is no project to delete. DeviOS itself and Just talk always stay."); return; }
    view_pick("Delete which project?", l, n, cmds_run);
}

#define SESS_MAX 60
static struct sess { char file[100], talk[64], when[16], title[90]; } ss[SESS_MAX];
static int nss;

static void title_of(struct sess *s)                         /* the owner's first words in it */
{
    char p[200], *d = 0;
    size_t n = 0;
    strlcpy(s->title, "(nothing asked)", sizeof s->title);
    ksnprintf(p, sizeof p, "%s/%s", P.dir, s->file);
    if (vfs_read_all(p, (void **)&d, &n, 1 << 20) || !d) return;
    for (char *l = d; l && l < d + n; ) {
        char *e = memchr(l, '\n', (size_t)(d + n - l));
        if (!strncmp(l, "msg=0:", 6)) {
            int k = 0;
            for (char *q = l + 6; q < (e ? e : d + n) && k < (int)sizeof s->title - 1; q++) {
                char c = *q;
                if (c == '\\' && q + 1 < (e ? e : d + n)) { q++; c = *q == 'n' || *q == 't' || *q == 'r' ? ' ' : *q; }
                s->title[k++] = c;
            }
            s->title[k] = 0;
            break;
        }
        l = e ? e + 1 : 0;
    }
    kmfree(d);
}

static int newer(const void *a, const void *b) { return strcmp(((const struct sess *)b)->when, ((const struct sess *)a)->when); }

static void sessions_read(void)
{
    int err;
    vfs_file *d = vfs_open(P.dir, O_RDONLY, 0, &err);
    struct vfs_dirent de;
    nss = 0;
    if (!d) return;
    while (nss < SESS_MAX && vfs_readdir(d, &de) > 0) {
        int n = (int)strlen(de.name);
        if (n < 4 + 1 + 14 + 6 || strncmp(de.name, "old-", 4) || strcmp(de.name + n - 6, ".state") || de.name[n - 6 - 15] != '-') continue;
        struct sess *s = &ss[nss];
        strlcpy(s->file, de.name, sizeof s->file);
        strlcpy(s->when, de.name + n - 6 - 14, 15);
        strlcpy(s->talk, de.name + 4, KMIN((size_t)(n - 4 - 6 - 15) + 1, sizeof s->talk));
        if (strchr(s->talk, '~')) *strchr(s->talk, '~') = 0;           /* a further session's talk belongs to its project (bld_sess.c) */
        const char *id = strncmp(s->talk, "project-", 8) ? 0 : s->talk + 8;
        if (strcmp(s->talk, "main") && (!id || !proj_find(id))) continue;          /* its project is gone */
        nss++;
    }
    vfs_close(d);
    kqsort(ss, (size_t)nss, sizeof ss[0], newer);
    for (int i = 0; i < nss; i++) title_of(&ss[i]);
}

static const char *talk_name(const char *talk)
{
    const struct proj *p = strncmp(talk, "project-", 8) ? 0 : proj_find(talk + 8);
    return !p ? "Just talk" : !strcmp(p->id, DEVIOS) ? "DeviOS" : p->name;
}

static void sessions(void)
{
    static struct pick l[SESS_MAX + 40];
    int n = 0;
    sessions_read();
    memset(l, 0, sizeof l);
    strlcpy(l[n].label, "Just talk", sizeof l[0].label);
    strlcpy(l[n].hint, !proj_open_id[0] ? "open now" : "", sizeof l[0].hint);
    l[n].icon = VI_CHAT;
    l[n].id = C_TALK; l[n++].arg = -1;
    for (int i = 0; i < nproj && n < 40; i++) {
        strlcpy(l[n].label, !strcmp(proj[i].id, DEVIOS) ? "DeviOS" : proj[i].name, sizeof l[0].label);
        strlcpy(l[n].hint, !strcmp(proj[i].id, proj_open_id) ? "open now" : "project", sizeof l[0].hint);
        l[n].icon = !strcmp(proj[i].id, DEVIOS) ? VI_GEAR : VI_APP;
        l[n].id = C_TALK; l[n++].arg = i;
    }
    for (int i = 0; i < nss; i++, n++) {
        const char *w = ss[i].when;
        strlcpy(l[n].label, ss[i].title, sizeof l[0].label);
        ksnprintf(l[n].hint, sizeof l[0].hint, "%.2s-%.2s %.2s:%.2s  %.20s", w + 4, w + 6, w + 8, w + 10, talk_name(ss[i].talk));
        l[n].icon = VI_CLOCK;
        l[n].id = C_OLD; l[n].arg = i;
    }
    view_pick("Sessions", l, n, cmds_run);
}

/* the sessions of the open talk for the Window look's sidebar: a copy of their names, read again only when something changed */
static struct sess side_ss[SESS_MAX];
static int nside, side_read;
static char side_for[64];
void sess_refresh(void)
{
    sessions_read();
    nside = 0;
    for (int i = 0; i < nss; i++) if (!strcmp(ss[i].talk, talk_file)) side_ss[nside++] = ss[i];
    strlcpy(side_for, talk_file, sizeof side_for);
    side_read = 1;
}
int sess_count(void)
{
    if (!side_read || strcmp(side_for, talk_file)) sess_refresh();
    return nside;
}
const char *sess_title(int i) { return i >= 0 && i < nside ? side_ss[i].title : ""; }
const char *sess_when(int i)
{
    static char t[24];
    const char *w = i >= 0 && i < nside ? side_ss[i].when : "00000000000000";
    ksnprintf(t, sizeof t, "%.2s-%.2s %.2s:%.2s", w + 4, w + 6, w + 8, w + 10);
    return t;
}
static void resume(int i);
void sess_open(int i)
{
    if (i < 0 || i >= nside) return;
    char f[100];
    strlcpy(f, side_ss[i].file, sizeof f);
    sessions_read();
    for (int j = 0; j < nss; j++) if (!strcmp(ss[j].file, f)) { resume(j); return; }
    view_say("That session is not there any more.");
    sess_refresh();
}

static void resume(int i)                                    /* an old session takes the place of the open one, which is put aside; or opens beside it */
{
    char from[200], to[160];
    struct sess s;
    if (i < 0 || i >= nss) return;
    s = ss[i];
    const char *id = strcmp(s.talk, "main") ? s.talk + 8 : "";
    if ((talk_busy || nmsg || strcmp(id, proj_open_id)) && sess_count_open() < SESS_OPEN && !win_chat) {     /* this one stays: the old one in a tab of its own */
        ksnprintf(from, sizeof from, "%s/%s", P.dir, s.file);
        if (sess_add(id, 0) < 0) return;
        ksnprintf(to, sizeof to, "%s/%s.state", P.dir, talk_file);
        if (dv_rename(from, to)) { view_say("That session could not be opened."); return; }
        talk_reload();
        sess_refresh();
        klog(KLOG_INFO, "dv-builder: an older session is open again beside the others (%d messages)", nmsg);
        return;
    }
    if (talk_busy) { view_say("The model is still answering. Wait for it, or press Esc twice."); return; }
    if (strcmp(id, proj_open_id)) proj_open(id, 0);
    if (strcmp(talk_file, s.talk)) return;
    card_drop();
    aside();
    ksnprintf(from, sizeof from, "%s/%s", P.dir, s.file);
    ksnprintf(to, sizeof to, "%s/%s.state", P.dir, talk_file);
    if (dv_rename(from, to)) { view_say("That session could not be opened."); return; }
    undo_forget();
    talk_reload();
    sess_refresh();
    klog(KLOG_INFO, "dv-builder: an older session is open again (%d messages)", nmsg);
}

/* ------------------------------------------------------------ the models the server has */
static struct pick mp[40];
static int nmp;
static void models_came(const char *p, int n)
{
    const char *e = p + n, *t, *d = js_get(p, e, "data");
    struct sb s = { 0 };
    for (int i = 0; (t = js_at(d, e, i)) && nmp < (int)KARRAY_SIZE(mp); i++) {
        s.n = 0;
        if (js_str(js_get(t, e, "id"), e, &s) || !s.n) continue;
        memset(&mp[nmp], 0, sizeof mp[0]);
        strlcpy(mp[nmp].label, s.p, sizeof mp[0].label);
        strlcpy(mp[nmp].hint, !strcmp(s.p, talk_model) ? "picked" : "", sizeof mp[0].hint);
        mp[nmp].id = C_MODEL;
        mp[nmp].arg = nmp;
        mp[nmp].icon = VI_CHIP;
        nmp++;
    }
    sb_free(&s);
}
static void models_done(int err, int http)
{
    (void)http;
    if (err || nmp < 2) { view_say(err ? "The model's server could not be asked which models it has." : "The server on your PC has no other model."); return; }
    view_pick("Models", mp, nmp, cmds_run);
}
static void models(void)
{
    if (talk_busy) { view_say("The model is still answering. Wait for it, or press Esc twice."); return; }
    memset(mp, 0, sizeof mp[0]);
    strlcpy(mp[0].label, "The one the server gives first", sizeof mp[0].label);
    strlcpy(mp[0].hint, talk_model[0] ? "" : "picked", sizeof mp[0].hint);
    mp[0].id = C_MODEL;
    mp[0].arg = -1;
    mp[0].icon = VI_CHIP;
    nmp = 1;
    if (net_start(0, 0, "/v1/models", 0, models_came, models_done)) view_say("The model's server could not be asked which models it has.");
}

/* ------------------------------------------------------------ help */
static void help(void)
{
    static struct sb t;
    sb_free(&t);
    sb_put(&t, "## Commands\n\nType / and the name, or press Ctrl+P and pick one.\n\n", -1);
    for (int i = 0; i < (int)KARRAY_SIZE(cmds); i++) sb_fmt(&t, "- `/%s` %s\n", cmds[i].key, cmds[i].label);
    sb_put(&t, "\n## Sessions\n\nA new session (`/new`, New session, the + in the row of sessions) starts clean: no project and an empty talk. It works on a "
               "project only when you pick one at the left or in `/sessions`. `/fork` opens a new session beside this one on the same project, with a copy "
               "of the talk so far; from there each goes its own way, and only this one can undo what it did. Up to eight are open at once.\n"
               "\n## Deleting a project\n\n`/delete-project`, or \"Delete this project\" at the project: the keeper asks you on its card. Its folder, its "
               "versions and its talks are kept 7 days in DeviBuilder's trash, then erased; its Start menu entry goes at once. DeviOS itself and Just talk "
               "are never deleted, nor a project that another session has open.\n", -1);
    sb_put(&t, "\n## Keys\n\n- `enter` send, `shift+enter` a new line\n- `tab` BUILD or PLAN: PLAN only reads and proposes, it changes nothing\n"
               "- `ctrl+p` the commands\n- `esc esc` interrupt the answer (the Window look: its Stop button too); `esc` in an empty input puts the window away\n"
               "- `enter` in an empty input while a question waits: DeviBuilder's card on top\n- `page up`, `page down` scroll the talk\n"
               "\n## Asking you\n\nWhat needs your yes stands on DeviBuilder's own card: Allow once, Always, Reject. Only your click there counts. "
               "Always holds for exactly the same thing until DeviBuilder starts again, and never for what cannot be undone.\n", -1);
    view_over("Help", &t, 0);
}

void cmds_run(int id, int arg)
{
    switch (id) {
    case C_NEW: new_session(); break;
    case C_SESSIONS: sessions(); break;
    case C_UNDO: undo_last(); break;
    case C_REDO: undo_redo(); break;
    case C_COMPACT: undo_forget(); talk_compact(); break;
    case C_MODELS: models(); break;
    case C_AGENT: view_agent_toggle(); break;
    case C_THINK: think_shown = !think_shown; talk_save(0); break;
    case C_FULL: tools_press(FULL ? B_FULLOFF : B_FULL, 0); break;
    case C_FENCE: tools_press(B_FENCE, 0); break;
    case C_HISTORY: tools_press(B_HIST, 0); break;
    case C_VERSIONS: tools_press(B_VERSIONS, 0); break;
    case C_NEWAPP: tools_press(B_NEWAPP, 0); break;
    case C_HELP: help(); break;
    case C_LOOK: look(); break;
    case C_LOOKSET: view_look_set(arg); break;
    case C_TALK:
        if (talk_busy) view_say("The model is still answering. Wait for it, or press Esc twice.");
        else proj_open(arg < 0 || arg >= nproj ? "" : proj[arg].id, 0);
        break;
    case C_OLD: resume(arg); break;
    case C_FORK: fork_session(); break;
    case C_DELETE: delete_pick(); break;
    case C_DELPROJ: if (arg >= 0 && arg < nproj) proj_delete(proj[arg].id); break;
    case C_MODEL:
        strlcpy(talk_model, arg >= 0 && arg < nmp ? mp[arg].label : "", sizeof talk_model);
        talk_save(0);
        klog(KLOG_INFO, "dv-builder: another model was picked");
        break;
    }
    view_dirty = 1;
}

int cmds_enter(void)                                         /* Enter in an empty input: a question waits, its card comes on top */
{
    if (!card_on()) return 0;
    ask_show(KS_CARD);
    return 1;
}
