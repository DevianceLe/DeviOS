/* bld_cmds.c -- the commands (builder.h): what "/" and Ctrl+P offer (chatprog.cmds, .cmd), and the lists they open: the sessions and the models.
 * A session is a talk: each project has the one that is open, and a talk that is put aside goes as old-<its file>-<time>.state beside it, where
 * /sessions finds it again.  /new opens a clean session (no project, an empty talk: bld_sess.c), /fork one on the same project with a copy of the
 * talk, /delete-project asks the keeper to delete a project (bld_proj.c).  Nothing here is a right of its own: Full mode, the fence and deleting a
 * project open the keeper's cards, as the buttons at the side do. */
#include "builder.h"

enum { C_NEW = 1, C_SESSIONS, C_UNDO, C_REDO, C_COMPACT, C_MODELS, C_AGENT, C_THINK, C_FULL, C_FENCE, C_HISTORY, C_VERSIONS, C_NEWAPP, C_HELP,
       C_TALK, C_OLD, C_MODEL, C_LOOK, C_LOOKSET, C_FORK, C_DELETE, C_DELPROJ, C_NEWIN, C_RENAME, C_OPENDIR };
static const struct { const char *key, *label; int id, icon; } cmds[] = {
    { "new", "New session: no project, an empty talk", C_NEW, VI_PLUS }, { "new-here", "New session in this project: an empty talk", C_NEWIN, VI_PLUS },
    { "sessions", "Sessions of every project", C_SESSIONS, VI_CLOCK }, { "rename", "Rename this session", C_RENAME, VI_EDIT },
    { "open-folder", "Open a folder as a project", C_OPENDIR, VI_FOLDER },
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

/* A file of the talks that leaves the folder (renamed, deleted, to the trash) is named in TALKS/.gone: the keeper keeps a copy of the talks in the
 * account (kp_talks.c), and without that line it would bring the file back at the next start */
void talk_gone(const char *file)
{
    char p[200], l[120];
    ksnprintf(p, sizeof p, "%s/.gone", P.dir);
    int n = ksnprintf(l, sizeof l, "%s\n", file), fd = dv_open(p, DV_O_WRONLY | DV_O_CREAT | DV_O_APPEND | DV_O_CLOEXEC, 0600);
    if (fd < 0) return;
    dv_write(fd, l, (size_t)KMIN(n, (int)sizeof l - 1));
    dv_close(fd);
}
void talk_moved(const char *from, const char *to)            /* .state and .older of talk `from` are `to`'s now; a .state written there already stays */
{
    char a[200], b[200], g[120];
    struct vfs_stat st;
    for (int k = 0; k < 2; k++) {
        const char *x = k ? ".older" : ".state";
        ksnprintf(a, sizeof a, "%s/%s%s", P.dir, from, x);
        ksnprintf(b, sizeof b, "%s/%s%s", P.dir, to, x);
        if (vfs_stat(a, &st)) continue;
        int e = !k && !vfs_stat(b, &st) ? dv_unlink(a) : dv_rename(a, b);
        ksnprintf(g, sizeof g, "%s%s", from, x);
        if (!e) talk_gone(g);
    }
}

static void new_session(void);
void cmds_put_aside(const char *talk)                        /* TALK.state into the list of sessions, as old-BASE-TIME.state: BASE without "~N" */
{
    char to[200], s[20], base[64], t[100];
    struct vfs_stat st;
    strlcpy(base, talk, sizeof base);
    if (strchr(base, '~')) *strchr(base, '~') = 0;
    stamp(s, sizeof s);
    for (int i = 0; i < 100; i++) {                          /* two in the same second: the second one a second later, never over the other */
        ksnprintf(t, sizeof t, "old-%s-%s", base, s);
        ksnprintf(to, sizeof to, "%s/%s.state", P.dir, t);
        if (vfs_stat(to, &st)) break;
        ksnprintf(s, sizeof s, "%014ld", kstrtol(s, 0, 10) + 1);
    }
    ksnprintf(to, sizeof to, "%s/%s.state", P.dir, talk);
    if (vfs_stat(to, &st)) { klog(KLOG_WARN, "dv-builder: the session could not be put aside"); return; }
    talk_moved(talk, t);
}
static void aside(void)                                      /* the talk here goes into the list of sessions */
{
    char f[160];
    if (!nmsg) {                                             /* nothing in it: a further session's file goes, the project's own stays */
        ksnprintf(f, sizeof f, "%s/%s.state", P.dir, talk_file);
        if (strchr(talk_file, '~') && !dv_unlink(f)) { ksnprintf(f, sizeof f, "%s.state", talk_file); talk_gone(f); }
        return;
    }
    talk_save(0);
    cmds_put_aside(talk_file);
    sess_refresh();
}
void cmds_aside(void) { aside(); }

void cmds_new(void) { new_session(); }
/* A new session is clean ("I don't want it working on a different project unless I said so"): Just talk, an empty talk.  Beside the
 * ones that are open while there is room; when this one has nothing in it, or eight are open, this one begins again in its place (its talk aside).
 * "+ New session" at a project's sessions is the same in that project (proj_new_session) */
static void new_session(void)
{
    if (win_chat) { card_drop(); aside(); undo_forget(); todo_clear(); talk_new(); return; }      /* the Help chat: its one talk begins again */
    if ((nmsg || talk_busy) && sess_count_open() < SESS_OPEN) { int e = sess_empty_of(""); if (e >= 0) sess_show(e); else sess_add("", 0); return; }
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
        if (!strcmp(proj[i].id, DEVIOS) || proj[i].folder) continue;
        int o = sess_proj_open_in(proj[i].id);
        strlcpy(l[n].label, proj[i].name, sizeof l[0].label);
        if (!strcmp(proj[i].id, proj_open_id)) strlcpy(l[n].hint, "open in this session", sizeof l[0].hint);
        else if (o >= 0) ksnprintf(l[n].hint, sizeof l[0].hint, "open in session %d", o + 1);
        else strlcpy(l[n].hint, proj[i].build ? (proj[i].start ? "in Start" : "built") : "not built", sizeof l[0].hint);
        l[n].icon = VI_APP;
        l[n].id = C_DELPROJ;
        l[n++].arg = i;
    }
    if (!n) { view_say("There is no project to delete. DeviOS itself and Just talk always stay; a folder you opened is forgotten at the project (its files stay)."); return; }
    view_pick("Delete which project?", l, n, cmds_run);
}

/* ------------------------------------------------------------ the list of sessions:  project-ID.state, project-ID~N.state and
 * old-project-ID-TIME.state are the project's; main, main~N and old-main-TIME are Just talk's.  A talk with nothing in it is left out unless it is
 * open.  Its title: title= (the owner's /rename, or the first words asked, which bld_sess.c keeps), else the first words in the file; its time: when
 * it was last written.  Newest first. */
#define SESS_MAX 200
static struct sess { char file[100], talk[64], proj[40], title[90]; long long when; int tab; } ss[SESS_MAX], side_ss[SESS_MAX];
static int nss, nside, side_read;
static char side_for[40];

static int talk_of_file(const char *name, char talk[64], char id[40])     /* "old-main-20261231120000.state": its talk (the name) and project */
{
    char t[100];
    size_t n = strlen(name);
    if (n < 7 || n >= 64 + 6 || strcmp(name + n - 6, ".state")) return 0;
    strlcpy(t, name, n - 6 + 1);
    strlcpy(talk, t, 64);
    if (!strncmp(t, "old-", 4)) {
        size_t l = strlen(t);
        if (l < 4 + 4 + 15 || t[l - 15] != '-') return 0;
        for (size_t k = l - 14; k < l; k++) if (!k_isdigit((uint8_t)t[k])) return 0;
        t[l - 15] = 0;
        memmove(t, t + 4, strlen(t + 4) + 1);
    }
    return talk_proj(t, id);
}

static char *head;                                           /* the first part of a talk's file */
#define HEAD_MAX (256 * 1024)
static int title_of(struct sess *s)                          /* 0: nothing was said in it */
{
    char p[200];
    int has = 0, n = 0;
    s->title[0] = 0;
    if (!head && !(head = kmalloc(HEAD_MAX))) return 1;
    ksnprintf(p, sizeof p, "%s/%s", P.dir, s->file);
    int fd = dv_open(p, DV_O_CLOEXEC, 0);
    if (fd < 0) return 0;
    for (int want = 32 * 1024; ; want = HEAD_MAX) {          /* the head is mostly short: more only when the lines are not in it */
        for (long r; n < want && (r = dv_read(fd, head + n, (size_t)(want - n))) > 0; ) n += (int)r;
        int k = 0;
        has = 0;
        s->title[0] = 0;
        for (char *l = head, *e; l < head + n && (!has || !s->title[0]); l = e + 1) {
            if (!(e = memchr(l, '\n', (size_t)(head + n - l)))) break;
            if (!strncmp(l, "title=", 6)) {
                k = 0;
                for (char *q = l + 6; q < e && k < (int)sizeof s->title - 1; q++) s->title[k++] = (uint8_t)*q < ' ' ? ' ' : *q;
                s->title[k] = 0;
            } else if (!strncmp(l, "msg=", 4)) {
                has = 1;
                if (s->title[0] || strncmp(l, "msg=0:", 6)) continue;
                k = 0;
                for (char *q = l + 6; q < e && k < (int)sizeof s->title - 1; q++) {
                    char c = *q;
                    if (c == '\\' && q + 1 < e) { q++; if (*q == 'n') break; c = *q == 't' || *q == 'r' ? ' ' : *q; }
                    s->title[k++] = (uint8_t)c < ' ' ? ' ' : c;
                }
                s->title[k] = 0;
            }
        }
        if ((has && s->title[0]) || n < want || want == HEAD_MAX) break;
    }
    dv_close(fd);
    if (n == HEAD_MAX) has = 1;                              /* a long head: there is a talk behind it */
    if (has && !s->title[0]) strlcpy(s->title, "(nothing asked)", sizeof s->title);
    return has;
}

static int newer(const void *a, const void *b)
{
    long long x = ((const struct sess *)a)->when, y = ((const struct sess *)b)->when;
    return x < y ? 1 : x > y ? -1 : strcmp(((const struct sess *)a)->talk, ((const struct sess *)b)->talk);
}

static int sessions_read(struct sess *ss, const char *only, int all)      /* only: the sessions of that project ("" Just talk); all: of every project.  How many */
{
    int nss = 0;
    int err;
    char p[200], talk[64], id[40];
    struct vfs_dirent de;
    vfs_file *d = vfs_open(P.dir, O_RDONLY, 0, &err);
    while (d && nss < SESS_MAX && vfs_readdir(d, &de) > 0) {
        struct vfs_stat st;
        if (!talk_of_file(de.name, talk, id) || (!all && strcmp(id, only)) || (id[0] && nproj && !proj_find(id))) continue;     /* its project is gone */
        ksnprintf(p, sizeof p, "%s/%s", P.dir, de.name);
        if (vfs_stat(p, &st)) continue;
        struct sess *s = &ss[nss];
        strlcpy(s->file, de.name, sizeof s->file);
        strlcpy(s->talk, talk, sizeof s->talk);
        strlcpy(s->proj, id, sizeof s->proj);
        s->when = st.mtime;
        s->tab = -1;
        nss++;
    }
    if (d) vfs_close(d);
    for (int i = 0; i < SESS_OPEN; i++) {                    /* the open ones: their tab, their title as it is now */
        const char *pr, *tk, *ti;
        if (!sess_tab_info(i, &pr, &tk, &ti) || (!all && strcmp(pr, only))) continue;
        int j = 0;
        while (j < nss && strcmp(ss[j].talk, tk)) j++;
        if (j == nss) {
            if (nss == SESS_MAX) continue;
            memset(&ss[nss], 0, sizeof ss[0]);
            strlcpy(ss[nss].talk, tk, sizeof ss[0].talk);
            strlcpy(ss[nss].proj, pr, sizeof ss[0].proj);
            ss[nss++].when = (long long)clock_time();
        }
        ss[j].tab = i;
        strlcpy(ss[j].title, ti, sizeof ss[0].title);
    }
    for (int i = 0; i < nss; i++) if (ss[i].tab < 0 && !title_of(&ss[i])) ss[i--] = ss[--nss];      /* nothing said in it */
    kqsort(ss, (size_t)nss, sizeof ss[0], newer);
    return nss;
}

static const char *proj_label(const char *id)
{
    const struct proj *p = id[0] ? proj_find(id) : 0;
    return !id[0] ? "Just talk" : !strcmp(id, DEVIOS) ? "DeviOS" : p ? p->name : id;
}
static void when_text(long long when, char *t, int cap)
{
    struct clock_tm m;
    clock_localtime(when, &m);
    ksnprintf(t, (size_t)cap, "%02d-%02d %02d:%02d", m.mon, m.mday, m.hour, m.min);
}

static void sessions(void)                                   /* /sessions: the projects, then every session of every one, newest first */
{
    static struct pick l[SESS_MAX + 100];
    int n = 0;
    char w[24];
    nss = sessions_read(ss, "", 1);
    memset(l, 0, sizeof l);
    strlcpy(l[n].label, "Just talk", sizeof l[0].label);
    strlcpy(l[n].hint, !proj_open_id[0] ? "open now" : "a new session", sizeof l[0].hint);
    l[n].icon = VI_CHAT;
    l[n].id = C_TALK; l[n++].arg = -1;
    for (int i = 0; i < nproj && n < 100; i++) {
        strlcpy(l[n].label, !strcmp(proj[i].id, DEVIOS) ? "DeviOS" : proj[i].name, sizeof l[0].label);
        strlcpy(l[n].hint, !strcmp(proj[i].id, proj_open_id) ? "open now" : proj[i].folder ? proj[i].path : "a new session", sizeof l[0].hint);
        l[n].icon = !strcmp(proj[i].id, DEVIOS) ? VI_GEAR : proj[i].folder ? VI_FOLDER : VI_APP;
        l[n].id = C_TALK; l[n++].arg = i;
    }
    for (int i = 0; i < nss && n < (int)KARRAY_SIZE(l); i++, n++) {
        when_text(ss[i].when, w, sizeof w);
        strlcpy(l[n].label, ss[i].title, sizeof l[0].label);
        if (ss[i].tab >= 0) ksnprintf(l[n].hint, sizeof l[0].hint, "open: session %d  %.24s", ss[i].tab + 1, proj_label(ss[i].proj));
        else ksnprintf(l[n].hint, sizeof l[0].hint, "%s  %.24s", w, proj_label(ss[i].proj));
        l[n].icon = VI_CLOCK;
        l[n].id = C_OLD; l[n].arg = i;
    }
    view_pick("Sessions", l, n, cmds_run);
}

/* the sidebars: the sessions of the shown session's project, read again when something changed */
void sess_refresh(void)
{
    nside = sessions_read(side_ss, proj_open_id, 0);
    strlcpy(side_for, proj_open_id, sizeof side_for);
    side_read = 1;
    view_dirty = 1;
}
void sess_stale(void) { side_read = 0; view_dirty = 1; }  /* a session opened, closed, was shown or began again: read at the next drawing */
int sess_count(void)
{
    if (!side_read || strcmp(side_for, proj_open_id)) sess_refresh();
    return nside;
}
int sess_tab(int i) { return i >= 0 && i < nside ? side_ss[i].tab : -1; }
const char *sess_title(int i)
{
    const char *pr, *tk, *ti;
    if (i < 0 || i >= nside) return "";
    if (side_ss[i].tab >= 0 && sess_tab_info(side_ss[i].tab, &pr, &tk, &ti) && !strcmp(tk, side_ss[i].talk)) return ti;      /* as it is now */
    return side_ss[i].title;
}
const char *sess_when(int i)
{
    static char t[40];
    if (i < 0 || i >= nside) return "";
    if (side_ss[i].tab >= 0) { ksnprintf(t, sizeof t, side_ss[i].tab == sess_shown ? "open here" : "open: session %d", side_ss[i].tab + 1); return t; }
    when_text(side_ss[i].when, t, sizeof t);
    return t;
}

/* a session that is not open comes back: in the shown one when nothing is in it, else in a tab of its own; with eight open the shown one is put aside */
static void open_talk(const struct sess *s0)
{
    struct sess s = *s0;
    char from[200], to[200];
    struct vfs_stat st;
    int old = !strncmp(s.talk, "old-", 4), here = !nmsg && !talk_busy && !card_on();
    if (s.tab >= 0) { sess_show(s.tab); return; }
    ksnprintf(from, sizeof from, "%s/%s.state", P.dir, s.talk);
    if (vfs_stat(from, &st)) { view_say("That session is not there any more."); sess_refresh(); return; }
    if (!here && sess_count_open() >= SESS_OPEN && talk_busy) { view_say("Eight sessions are open, and this one is still answering. Close one (its \xC3\x97), or wait for this one."); return; }
    if (here || sess_count_open() >= SESS_OPEN) { if (nmsg || strcmp(proj_open_id, s.proj)) sess_renew_in(s.proj, 1); }
    else if (sess_add(s.proj, 0) < 0) return;
    ksnprintf(to, sizeof to, "%s/%s.state", P.dir, talk_file);  /* the empty file of the session it comes into goes */
    if (!dv_unlink(to)) { ksnprintf(to, sizeof to, "%s.state", talk_file); talk_gone(to); }
    if (old) talk_moved(s.talk, talk_file);                  /* its file takes the session's name: an old one is a session again */
    else strlcpy(talk_file, s.talk, sizeof talk_file);      /* it keeps its own name */
    undo_forget();
    talk_reload();
    sess_show(sess_now);
    sess_refresh();
    klog(KLOG_INFO, "dv-builder: a session is open again (%d messages)", nmsg);
}
void sess_open(int i) { if (i >= 0 && i < nside) open_talk(&side_ss[i]); }
static void resume(int i) { if (i >= 0 && i < nss) open_talk(&ss[i]); }

#define TRASH_DAYS 7
void sess_del(int i)                                         /* to DeviBuilder's trash, TALKS/.trash/s-TALK-TIME (bld_proj.c erases it after 7 days) */
{
    char dir[200], from[200], to[260], g[100];
    struct vfs_stat st;
    if (i < 0 || i >= nside) return;
    struct sess s = side_ss[i];
    if (s.tab >= 0) {
        if (sess_busy(s.tab)) { view_say("That session is still at work: stop it first (Esc twice), then delete it."); return; }
        sess_close_drop(s.tab);
    }
    ksnprintf(dir, sizeof dir, "%s/.trash/s-%s-%lld", P.dir, s.talk, (long long)clock_time());
    int moved = 0;
    for (int k = 0; k < 2; k++) {
        ksnprintf(from, sizeof from, "%s/%s%s", P.dir, s.talk, k ? ".older" : ".state");
        if (vfs_stat(from, &st)) continue;
        if (!moved && vfs_mkdir_p(dir, 0700)) { view_say("The session could not be deleted."); return; }
        ksnprintf(to, sizeof to, "%s/%s%s", dir, s.talk, k ? ".older" : ".state");
        if (!dv_rename(from, to)) { moved++; ksnprintf(g, sizeof g, "%s%s", s.talk, k ? ".older" : ".state"); talk_gone(g); }
    }
    sess_refresh();
    proj_trash_sweep();
    char t[200];
    ksnprintf(t, sizeof t, "\"%.60s\" is deleted. It is kept %d days in DeviBuilder's trash, then erased.", s.title[0] ? s.title : "The session", TRASH_DAYS);
    view_say(t);
    klog(KLOG_INFO, "dv-builder: a session was deleted (%d files to the trash)", moved);
}

/* /rename: the words typed next name the shown session (chatprog.take), within three minutes and in the same session */
static int renaming = -1;
static uint64_t rename_at;
static void rename_ask(void)
{
    if (renaming == sess_now) { renaming = -1; view_say("The name stays as it was."); return; }
    renaming = sess_now;
    rename_at = clock_ms();
    if (!in.n) {                                             /* the name it has now, to change */
        const char *pr, *tk, *ti;
        if (sess_tab_info(sess_now, &pr, &tk, &ti) && strcmp(ti, "New session")) { sb_put(&in, ti, -1); in_sel = 0; in_car = in.n; }
    }
    view_say("Type the session's new name and press Enter. /rename again keeps the name it has.");
}
int cmds_take(const char *t, int n)
{
    if (renaming < 0 || renaming != sess_now || clock_ms() - rename_at > 180000) { renaming = -1; return 0; }
    renaming = -1;
    sess_rename(t, n);
    char m[140];
    ksnprintf(m, sizeof m, "This session is named \"%.100s\" now.", sess_name);
    view_say(m);
    return 1;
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
    sb_put(&t, "\n## Projects and sessions\n\nA project is an app made here, DeviOS itself, or a folder of yours that you opened (Open folder at the left, "
               "`/open-folder`; or tell DeviBuilder where it is, and say yes on its card). Each project has its own sessions, listed under Sessions at the left "
               "with their names and times, the newest first. A click on a project starts a clean session in it; \"+ New session in ...\" "
               "(`/new-here`) starts another one there. A clean session has nothing of another talk: no messages, to-do or plan, only the project's files. "
               "A click on an older session opens it again, to go on with it; `/rename` names the session that is open, and its \xC3\x97 at the left "
               "deletes one (it is kept 7 days in DeviBuilder's trash).\n\nA new session (`/new`, New session, the + in the row of sessions) starts with no "
               "project and an empty talk. `/fork` opens a new session beside this one on the same project, with a copy of the talk so far; from there "
               "each goes its own way, and only this one can undo what it did. Up to eight are open at once. A wish about DeviOS itself is worked on in the "
               "session where you said it.\n"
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
    case C_TALK: proj_pick(arg < 0 || arg >= nproj ? "" : proj[arg].id); break;
    case C_NEWIN: proj_new_session(); break;
    case C_RENAME: rename_ask(); break;
    case C_OPENDIR: proj_open_folder(); break;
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
