/* bld_sess.c -- several sessions side by side (builder.h; owner "I want to make multiple sessions on devibuilder even in DeviOS
 * related activities").
 *
 * A session is a talk with everything that goes with it: its project (an app, DeviOS itself or none), the answer that runs, its calls, its card,
 * its to-do, what /undo can take back, its app.  Up to SESS_OPEN are open at once; one is shown, the others go on working.  The program is written
 * for one talk, so its variables stay as they are: each file names those that are a talk's own (talk_vars, build_vars ...).  The LOADED session
 * has them, every other one keeps a copy here, and sess_use() swaps.  What comes for a session (the keeper's answers, the model's words) is handled
 * with that session loaded (bld_link.c); the window's events, its drawing and its timer with the shown one.
 *
 * Talk files: a project's first talk is project-ID.state (main.state without a project), as always; another session of it is project-ID~N.state.
 * Closing that one puts its talk among the old sessions (old-project-ID-TIME.state).  TALKS/tabs lists the open ones, the shown one first, for
 * the next start.
 *
 * Claims: two sessions never change the same file at once.  A session that writes a file of an app holds it; in DeviOS's own tree it holds the
 * whole project (one change of DeviOS is open at a time in the keeper).  It holds it until its answer has ended.  The other one is told who holds
 * it, on the call's line too, and waits or asks the owner.  A session that closes or begins again holds nothing any more: what comes into its
 * place never inherits what it held.
 *
 * A new session is clean ("When I create a new session on devibuilder or a new tab I guess I don't want it working on a different
 * project unless I said so. What work is going on in that initial convo shouldn't be carrying over. Unless we forked it."): no project ("Just talk")
 * and an empty talk, its variables as they stood at the start.  It takes a project when the owner picks one.  Only /fork (bld_cmds.c) opens a
 * session with the same project and a copy of the talk so far; the fork's tab says "(fork)", and its state keeps that (fork=1). */
#include "builder.h"

#define VARS_MAX 200
static struct { void *p; size_t n; } var[VARS_MAX];
static int nvar;
static size_t total;
static char *first;                                          /* how the variables stood at the start: a new session begins so */
static int forked;                                           /* the loaded session is a fork (/fork): its tab says so */
static void unclaim(int i);

static struct osess {
    int on;
    char *save;                                              /* its variables while another one is loaded */
    struct msg *arr;                                         /* its messages; the first one's are chat_talk.c's own */
    int busy, card, held, queued, unseen, app;               /* as it stood when it was last loaded (look_at); app: run_tick() has work */
    char title[80], proj[40], talk[64];
} S[SESS_OPEN];
int sess_now, sess_shown;

static void sv(void *p, size_t n)
{
    if (nvar == VARS_MAX) { klog(KLOG_ERR, "dv-builder: too many variables of a session"); return; }
    var[nvar].p = p;
    var[nvar++].n = n;
    total += n;
}
static void put(char *to) { for (int i = 0; i < nvar; i++) { memcpy(to, var[i].p, var[i].n); to += var[i].n; } }
static void get(const char *from) { for (int i = 0; i < nvar; i++) { memcpy(var[i].p, from, var[i].n); from += var[i].n; } }

void sess_init(void)
{
    talk_vars(sv);
    view_vars(sv);
    ask_vars(sv); attach_vars(sv); build_vars(sv); calls_vars(sv); files_vars(sv); look_vars(sv); model_vars(sv); osbuild_vars(sv);
    proj_vars(sv); run_vars(sv); todo_vars(sv); undo_vars(sv); changes_vars(sv);
    sv(&forked, sizeof forked);
    first = kmalloc(total);
    S[0].save = kmalloc(total);
    if (!first || !S[0].save) { klog(KLOG_ERR, "dv-builder: no memory for sessions"); return; }
    put(first);
    S[0].on = 1;
    S[0].arr = msgs;
    klog(KLOG_INFO, "dv-builder: a session is %d variables, %d bytes", nvar, (int)total);
}

static const char *words(void)                               /* the owner's first question in the loaded talk */
{
    for (int i = 0; i < nmsg; i++) if (msgs[i].who == W_YOU && msgs[i].t.n) return msgs[i].t.p;
    return nmsg ? "This session" : "New session";
}
static void look_at(int i)                                   /* how the loaded session stands, for the tabs */
{
    struct osess *o = &S[i];
    if (o->busy && !talk_busy && i != sess_shown) o->unseen = 1;
    if (i == sess_shown) o->unseen = 0;
    o->busy = talk_busy;
    o->card = card_on();
    o->held = link_held(i);
    o->queued = model_queued();
    o->app = run_any();
    const char *w = words();
    int k = 0, most = (int)sizeof o->title - 1 - (forked ? 7 : 0);
    for (; w[k] && w[k] != '\n' && k < most; k++) o->title[k] = w[k];
    o->title[k] = 0;
    if (forked) strlcat(o->title, " (fork)", sizeof o->title);
    strlcpy(o->proj, proj_open_id, sizeof o->proj);
    strlcpy(o->talk, talk_file, sizeof o->talk);
}

void sess_use(int i)
{
    if (i == sess_now || i < 0 || i >= SESS_OPEN || !S[i].on || !first) return;
    look_at(sess_now);
    put(S[sess_now].save);
    get(S[i].save);
    sess_now = i;
    view_bg = i != sess_shown;
}

int sess_count_open(void) { int n = 0; for (int i = 0; i < SESS_OPEN; i++) n += S[i].on; return n; }
int sess_on(int i) { return i >= 0 && i < SESS_OPEN && S[i].on; }
int sess_busy(int i) { return !sess_on(i) ? 0 : i == sess_now ? talk_busy : S[i].busy; }
int sess_working(void) { int n = 0; for (int i = 0; i < SESS_OPEN; i++) n += sess_busy(i) || (S[i].on && i != sess_now && (S[i].card || S[i].held)); return n; }

const char *sess_label(int i)                                /* "session 2: Egg Timer", for a card; "" while it is the only one */
{
    static char t[60];
    if (!sess_on(i) || sess_count_open() < 2) return "";
    if (i == sess_now) look_at(i);
    const struct proj *p = S[i].proj[0] ? proj_find(S[i].proj) : 0;
    ksnprintf(t, sizeof t, "session %d: %.40s", i + 1, !S[i].proj[0] ? "Just talk" : !strcmp(S[i].proj, DEVIOS) ? "DeviOS" : p ? p->name : S[i].proj);
    return t;
}

/* ------------------------------------------------------------ opening, showing, closing */
static void tabs_save(void)
{
    struct sb b = { 0 };
    if (sess_now == sess_shown) look_at(sess_now);
    sb_fmt(&b, "%s\n", S[sess_shown].talk);
    for (int i = 0; i < SESS_OPEN; i++) if (S[i].on && i != sess_shown) sb_fmt(&b, "%s\n", S[i].talk);
    char f[200];
    ksnprintf(f, sizeof f, "%s/tabs", P.dir);
    if (b.p && !b.bad) vfs_write_all(f, b.p, (size_t)b.n);
    sb_free(&b);
}

void sess_show(int i)
{
    if (!sess_on(i)) return;
    sess_use(i);
    if (i != sess_shown) { sess_shown = i; view_switched(); }
    view_bg = 0;
    S[i].unseen = 0;
    proj_remember();
    tabs_save();
    view_dirty = 1;
}

int talk_proj(const char *talk, char id[40])                 /* "project-egg-timer~2": egg-timer; "main": "".  0: no talk of ours */
{
    char t[64], *z;
    strlcpy(t, talk, sizeof t);
    if ((z = strchr(t, '~'))) { if (!z[1] || kstrtol(z + 1, 0, 10) < 2) return 0; *z = 0; }
    if (!strcmp(t, "main")) { id[0] = 0; return 1; }
    if (strncmp(t, "project-", 8) || !t[8] || strlen(t + 8) > 24) return 0;
    char c[40];
    if (!proj_id(t + 8, c) || strcmp(c, t + 8)) return 0;
    strlcpy(id, t + 8, 40);
    return 1;
}

static int talk_open_in(const char *talk)                    /* the open session that has this talk, -1 none */
{
    for (int i = 0; i < SESS_OPEN; i++) if (S[i].on && !strcmp(i == sess_now ? talk_file : S[i].talk, talk)) return i;
    return -1;
}
int sess_with_talk(const char *talk) { int i = talk_open_in(talk); return i == sess_now ? -1 : i; }
int sess_proj_open_in(const char *id)                       /* another open session that has this project, -1 none */
{
    for (int i = 0; i < SESS_OPEN; i++) if (S[i].on && i != sess_now && !strcmp(S[i].proj, id)) return i;
    return -1;
}

/* the fork's mark, in the state beside the to-do (chatprog.save, .load): an older version skips the line */
void sess_fork_mark(void) { forked = 1; look_at(sess_now); }
void sess_state_save(struct sb *o) { todo_save(o); if (forked) sb_put(o, "fork=1\n", -1); }
int sess_state_load(const char *l, int n)
{
    if (!l) forked = 0;                                      /* a state begins */
    else if (n == 6 && !memcmp(l, "fork=1", 6)) { forked = 1; return 1; }
    return todo_load(l, n);
}

static int fresh(void)                                       /* a free place, loaded with a talk that has nothing in it yet; -1 none */
{
    int i = 0;
    while (i < SESS_OPEN && S[i].on) i++;
    if (i == SESS_OPEN || !first) return -1;
    if (!S[i].save && !(S[i].save = kmalloc(total))) return -1;
    if (!S[i].arr && !(S[i].arr = kzalloc(sizeof(struct msg) * MAXMSG))) return -1;
    look_at(sess_now);
    put(S[sess_now].save);
    get(first);
    msgs = S[i].arr;
    memset(&S[i], 0, offsetof(struct osess, save));
    S[i].on = 1;
    memset(S[i].title, 0, sizeof S[i].title);
    sess_now = i;
    view_bg = i != sess_shown;
    return i;
}

static void talk_name(const char *id, char *o, int cap)     /* a talk file for one more session of this project, there on no disk yet */
{
    struct vfs_stat st;
    char p[200];
    for (int n = 2; n < 100; n++) {
        if (*id) ksnprintf(o, (size_t)cap, "project-%s~%d", id, n); else ksnprintf(o, (size_t)cap, "main~%d", n);
        ksnprintf(p, sizeof p, "%s/%s.state", P.dir, o);
        if (talk_open_in(o) < 0 && vfs_stat(p, &st)) return;
    }
}

int sess_add(const char *id, const char *talk)               /* a new session, loaded and shown: project id, its talk file (0: a new one).  -1: no room */
{
    char t[64], pid[40];
    strlcpy(pid, id, sizeof pid);
    if (talk) strlcpy(t, talk, sizeof t); else talk_name(pid, t, sizeof t);
    int i = fresh();
    if (i < 0) { view_say("Eight sessions are open: close one first (its \xC3\x97 in the row of sessions)."); return -1; }
    strlcpy(proj_open_id, pid, sizeof proj_open_id);
    strlcpy(talk_file, t, sizeof talk_file);
    talk_load();
    look_at(i);
    proj_refresh(0);
    klog(KLOG_INFO, "dv-builder: session %d is open (%d at once)", i + 1, sess_count_open());
    sess_show(i);
    return i;
}

/* The loaded session begins again in its place, as a new one would: "Just talk", an empty talk, nothing of what it did (its app ends, its card and
 * what it asked are dropped, its undo, to-do, claims and the wish of "Change DeviOS" go).  keep 1: its talk goes among the old sessions first (New
 * session with eight open, closing the last one); 0: it is not kept here, its project was deleted and its talks go to the trash (bld_proj.c) */
void sess_renew(int keep)
{
    int i = sess_now;
    char was[64], t[64], id[40];
    if (!first) return;
    strlcpy(was, talk_file, sizeof was);
    card_drop();
    if (app_runs()) stop_app();
    if (talk_busy) talk_stop();
    link_drop_session(i);
    if (keep) cmds_aside();
    undo_forget();
    todo_clear();
    mend_later(0, 0, 0);
    os_wish_drop();
    talk_close();
    unclaim(i);
    if (keep && talk_proj(was, id) && !id[0]) strlcpy(t, was, sizeof t);    /* a talk without a project keeps its name: its file went aside, or was empty */
    else talk_name("", t, sizeof t);
    get(first);
    msgs = S[i].arr;
    S[i].busy = S[i].card = S[i].held = S[i].queued = S[i].app = 0;
    proj_open_id[0] = 0;
    strlcpy(talk_file, t, sizeof talk_file);
    talk_save(0);                                            /* empty: what stood in that file before is not taken up again */
    look_at(i);
    proj_refresh(0);
    if (i == sess_shown) { view_switched(); proj_remember(); tabs_save(); }
    sess_refresh();
    view_dirty = 1;
    klog(KLOG_INFO, "dv-builder: session %d begins again, as a new one", i + 1);
}

void sess_close(int i)
{
    if (!sess_on(i)) return;
    sess_use(i);
    if (sess_count_open() < 2) { sess_renew(1); return; }   /* the last one: it begins again, its talk among the old sessions */
    card_drop();
    if (app_runs()) stop_app();
    if (talk_busy) talk_stop();
    link_drop_session(i);
    if (strchr(talk_file, '~')) cmds_aside(); else talk_save(0);
    undo_forget();
    todo_clear();
    mend_later(0, 0, 0);
    os_wish_drop();
    talk_close();
    unclaim(i);
    S[i].on = 0;
    int j = sess_shown != i ? sess_shown : -1;
    for (int k = 1; j < 0 && k < SESS_OPEN; k++) {           /* the neighbour */
        if (sess_on(i - k)) j = i - k;
        else if (sess_on(i + k)) j = i + k;
    }
    S[j].unseen = 0;
    sess_now = j;                                            /* i's variables are dropped: nothing to save of them */
    get(S[j].save);
    sess_shown = -1;
    sess_show(j);
    klog(KLOG_INFO, "dv-builder: session %d closed", i + 1);
}

/* the start: the talks of the last time (tabs, the shown one first).  The first one proj_start() loads; here the others */
int sess_first(char *talk, int cap)                          /* the first line of tabs, when it is a talk that is there; 0 none */
{
    char f[200], l[64], id[40], *d = 0;
    size_t n = 0;
    struct vfs_stat st;
    int k = 0;
    ksnprintf(f, sizeof f, "%s/tabs", P.dir);
    if (vfs_read_all(f, (void **)&d, &n, 4096) || !d) return 0;
    while (k < (int)n && k < 63 && d[k] != '\n') { l[k] = d[k]; k++; }
    l[k] = 0;
    kmfree(d);
    if (!talk_proj(l, id) || (int)strlen(l) >= cap) return 0;
    ksnprintf(f, sizeof f, "%s/%s.state", P.dir, l);
    if (strchr(l, '~') && vfs_stat(f, &st)) return 0;       /* a further session's talk is there, or it is nothing */
    strlcpy(talk, l, (size_t)cap);
    return 1;
}

void sess_restore(void)
{
    char f[200], *d = 0, id[40];
    size_t n = 0;
    struct vfs_stat st;
    ksnprintf(f, sizeof f, "%s/tabs", P.dir);
    if (!vfs_read_all(f, (void **)&d, &n, 4096) && d) {
        int line = 0;
        for (char *l = d, *e; l && l < d + n; l = e ? e + 1 : 0, line++) {
            if ((e = memchr(l, '\n', (size_t)(d + n - l)))) *e = 0;
            if (!line || !talk_proj(l, id) || talk_open_in(l) >= 0) continue;
            ksnprintf(f, sizeof f, "%s/%s.state", P.dir, l);
            if (vfs_stat(f, &st)) continue;                      /* the list of projects is not here yet: a project that is gone says so on W_OPEN */
            char t[64];
            strlcpy(t, l, sizeof t);
            if (sess_add(id, t) < 0) break;
        }
        kmfree(d);
    }
    /* a talk of a session that no tab names (the window ended badly): among the old sessions, so nothing is lost */
    int err;
    vfs_file *dir = vfs_open(P.dir, O_RDONLY, 0, &err);
    struct vfs_dirent de;
    char left[8][64];
    int nl = 0;
    while (dir && nl < 8 && vfs_readdir(dir, &de) > 0) {
        size_t l = strlen(de.name);
        if (l < 8 || l > 63 || strcmp(de.name + l - 6, ".state") || !strchr(de.name, '~') || !strncmp(de.name, "old-", 4)) continue;
        de.name[l - 6] = 0;
        if (talk_proj(de.name, id) && talk_open_in(de.name) < 0) strlcpy(left[nl++], de.name, 64);
    }
    if (dir) vfs_close(dir);
    for (int i = 0; i < nl; i++) cmds_put_aside(left[i]);
    sess_show(0);
}

void sess_save_all(void)
{
    int was = sess_now;
    for (int i = 0; i < SESS_OPEN; i++) if (S[i].on) { sess_use(i); talk_save(0); }
    sess_use(was);
    if (sess_on(sess_shown)) tabs_save();
}

void sess_tick(void)                                         /* after every event: each session's own clock; the shown one is loaded afterwards */
{
    for (int i = 0; i < SESS_OPEN; i++) if (S[i].on && (i == sess_now || S[i].app)) { sess_use(i); run_tick(); }      /* a swap only where an app runs */
    sess_use(sess_shown);
    look_at(sess_now);
}

/* ------------------------------------------------------------ claims */
static struct claim { int sess; char proj[40], file[160]; } cl[64];
static int ncl;
static void unclaim(int i) { for (int k = 0; k < ncl; k++) if (cl[k].sess == i) cl[k--] = cl[--ncl]; }     /* it closes or begins again */
const char *sess_claim(const char *file)                     /* 0: this session may write it, and holds it now; else who holds it */
{
    int os = proj_os();
    for (int i = 0; i < ncl; i++) {
        struct claim *c = &cl[i];
        if (!sess_busy(c->sess)) { cl[i--] = cl[--ncl]; continue; }      /* its answer has ended: it holds nothing any more */
        if (c->sess != sess_now && !strcmp(c->proj, proj_open_id) && (os || !strcmp(c->file, file))) {
            static char who[80];
            ksnprintf(who, sizeof who, "%s", sess_label(c->sess));
            if (!who[0]) ksnprintf(who, sizeof who, "session %d", c->sess + 1);
            return who;
        }
    }
    for (int i = 0; i < ncl; i++) if (cl[i].sess == sess_now && !strcmp(cl[i].proj, proj_open_id) && (os || !strcmp(cl[i].file, file))) return 0;
    if (ncl < (int)KARRAY_SIZE(cl)) {
        cl[ncl].sess = sess_now;
        strlcpy(cl[ncl].proj, proj_open_id, sizeof cl[0].proj);
        strlcpy(cl[ncl++].file, os ? "" : file, sizeof cl[0].file);
    }
    return 0;
}
const char *sess_claims_of(int i)                            /* what session i holds now, in words, for its tab; 0 nothing */
{
    static char t[200];
    t[0] = 0;
    for (int k = 0; k < ncl; k++) if (cl[k].sess == i && sess_busy(i)) {
        if (t[0]) strlcat(t, ", ", sizeof t);
        strlcat(t, cl[k].file[0] ? cl[k].file : "DeviOS's source", sizeof t);
    }
    return t[0] ? t : 0;
}

/* ------------------------------------------------------------ the row of sessions over the talk (both looks), from two on */
int sess_tabs(int y)
{
    if (win_chat || sess_count_open() < 2) return y;
    look_at(sess_now);
    const struct font *f = view_font(UI_FONT_BODY), *sm = view_font(UI_FONT_SMALL);
    int win = view_look == LOOK_WINDOW, h = win ? 34 : view_ch + 6, x0 = win ? 12 : VIEW_PAD, pw = win ? 30 : 3 * view_cw;
    int n = sess_count_open(), room = win_w - x0 - pw - 12, tw = KMIN(win ? 220 : 26 * view_cw, room / n), x = x0;
    ui_fill(&view_gc, 0, y, win_w, h + 8, view_col(VC_BG));
    for (int i = 0; i < SESS_OPEN; i++) {
        if (!S[i].on) continue;
        struct osess *o = &S[i];
        int on = i == sess_shown, hot = hot_id == B_TAB && hot_arg == i, cx = x + tw - 26;
        ui_color c = on ? view_col(VC_TEXT) : view_col(VC_MUTED);
        if (on) view_round(x, y + 4, tw - 4, h, 8, (view_col(VC_FILL) & 0xFFFFFF) | 0x30000000u, view_col(VC_BORDER));
        else if (hot) view_round(x, y + 4, tw - 4, h, 8, view_col(VC_HOVER), 0);
        int ix = x + 8, iy = y + 4 + (h - 14) / 2;
        if (o->busy && !o->card && !o->held && !o->queued) view_spinner_at(ix, iy, 14, view_col(VC_ACCENT));
        else if (o->card || o->held) view_icon(VI_SHIELD, ix, iy, 14, view_col(VC_WARN));
        else if (o->queued) view_icon(VI_CLOCK, ix, iy, 14, view_col(VC_MUTED));
        else if (o->unseen) view_icon(VI_CHECK, ix, iy, 14, view_col(VC_OK));
        else view_icon(!o->proj[0] ? VI_CHAT : !strcmp(o->proj, DEVIOS) ? VI_GEAR : VI_APP, ix, iy, 14, view_col(VC_DIM));
        char t[120];
        ksnprintf(t, sizeof t, "%d  %s", i + 1, o->title);
        ui_text_box(&view_gc, on ? view_font(UI_FONT_BOLD) : f, (struct ui_rect){ x + 28, y + 4, cx - x - 30, h }, t, c, UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
        view_hit(x, y + 4, cx - x, h, B_TAB, i);
        int xh = hot_id == B_TABX && hot_arg == i;
        if (xh) view_round(cx, y + 4 + (h - 20) / 2, 20, 20, 5, view_col(VC_HOVER), 0);
        ui_text_box(&view_gc, sm, (struct ui_rect){ cx, y + 4, 20, h }, "\xC3\x97", xh ? view_col(VC_BAD) : view_col(VC_DIM), UI_ALIGN_CENTER | UI_VALIGN_MIDDLE);
        view_hit(cx, y + 4 + (h - 20) / 2, 20, 20, B_TABX, i);
        x += tw;
    }
    if (n < SESS_OPEN) {
        int hot = hot_id == B_NEW;
        if (hot) view_round(x, y + 4 + (h - 26) / 2, 26, 26, 6, view_col(VC_HOVER), 0);
        view_icon(VI_PLUS, x + 5, y + 4 + (h - 16) / 2, 16, hot ? view_col(VC_TEXT) : view_col(VC_MUTED));
        view_hit(x, y + 4, 26, h, B_NEW, 0);
    }
    ui_fill(&view_gc, 0, y + h + 7, win_w, 1, view_col(VC_BORDER));
    return y + h + 8;
}

const char *sess_tip(int i)                                  /* what a tab's state means, in words */
{
    if (!sess_on(i)) return "";
    if (i == sess_now) look_at(i);
    struct osess *o = &S[i];
    return o->card ? "waits for your click on its card" : o->held ? "waits until the card of another session has its answer" :
           o->queued ? "waits for its turn at the model (4 sessions are answered at once)" : o->busy ? "working" : o->unseen ? "done" : "";
}

int sess_press(int id, int arg)
{
    if (id == B_TAB) { if (arg != sess_shown) sess_show(arg); return 1; }
    if (id == B_TABX) { sess_close(arg); return 1; }
    return 0;
}
