/* bld_proj.c -- the projects (builder.h): which there are, and which one is open.  An app's project is a folder in /home/user/Projects that only the
 * keeper reaches; one project is DeviOS itself (bld_changes.c); and any folder of the owner's that they opened (Open folder, or the
 * keeper's card when the model asked with open_folder:  The keeper says what is there (K_PROJECTS), and
 * W_OPEN says which one the session's questions are about.
 * Sessions belong to a project ("when I start a new task I want to be able to do new tasks under my projects so it's a clean
 * session not carrying over other work that may not be done"): a project has as many talks as the owner started in it, project-ID.state and
 * project-ID~N.state, and those put aside, old-project-ID-TIME.state; "Just talk" has main, main~N and old-main-TIME.  The sidebar lists the shown
 * project's (bld_cmds.c).  Picking a project starts a clean session in it (proj_pick); nothing of another talk comes along.
 * The owner reads "version" for what the kit calls a build. */
#include "builder.h"

struct proj proj[100];
int nproj;
char proj_open_id[40];
int prev_build, last_build;
struct pfile files[64];
int nfiles;
static char loading[120];                                    /* DeviOS's source is unpacked the first time: how far */

const struct proj *proj_find(const char *id)
{
    for (int i = 0; i < nproj; i++) if (!strcmp(proj[i].id, id)) return &proj[i];
    return 0;
}
const struct proj *proj_cur(void) { return proj_open_id[0] ? proj_find(proj_open_id) : 0; }
int proj_os(void) { return !strcmp(proj_open_id, DEVIOS); }
int proj_folder(void) { const struct proj *p = proj_cur(); return p && p->folder; }
const char *proj_loading(void) { return loading[0] ? loading : 0; }

int proj_id(const char *name, char id[40])
{
    int n = 0;
    for (const char *s = name; *s && n < 24; s++) {
        char c = *s >= 'A' && *s <= 'Z' ? (char)(*s + 32) : *s;
        int ok = (c >= 'a' && c <= 'z') || (n && c >= '0' && c <= '9');
        if (ok) id[n++] = c;
        else if (n && id[n - 1] != '-') id[n++] = '-';
    }
    while (n && id[n - 1] == '-') n--;
    id[n] = 0;
    return n;
}

/* ------------------------------------------------------------ what there is: two questions at once, the open project's files and the list */
static struct answer *q_open, *q_list;
static void (*thens[8])(void);                               /* who waits for both */
static int nthen;

static void both_here(void)
{
    if (q_open || q_list) return;
    int n = nthen;
    void (*t[8])(void);
    memcpy(t, thens, sizeof t);
    nthen = 0;
    view_dirty = 1;
    for (int i = 0; i < n; i++) t[i]();
}

static void list_came(struct answer *a, struct kp_msg *m)
{
    struct kp_r r = kp_fields(m);
    (void)a;
    if (m->type != K_PROJECTS) return;
    int n = (int)kp_gu(&r);
    for (nproj = 0; nproj < n && nproj < (int)KARRAY_SIZE(proj) && !r.bad; nproj++) {
        struct proj *p = &proj[nproj];
        strlcpy(p->id, kp_gt(&r, 400, 0), sizeof p->id);
        strlcpy(p->name, kp_gt(&r, 400, 0), sizeof p->name);
        p->python = kp_gu(&r) != 0;
        p->build = (int)kp_gu(&r);
        p->start = kp_gu(&r) != 0;
        p->net = kp_gu(&r) != 0;
        p->out = p->folder = 0;
        p->path[0] = 0;
    }
    for (int m = (int)kp_gu(&r), i = 0; i < m && i < 100 && !r.bad; i++) {      /* then the apps outside the fence; an older keeper sends none */
        const char *id = kp_gt(&r, 400, 0);
        for (int k = 0; k < nproj; k++) if (!strcmp(proj[k].id, id)) proj[k].out = 1;
    }
    for (int k = (int)kp_gu(&r), i = 0; i < k && !r.bad && nproj < (int)KARRAY_SIZE(proj); i++) {   /* then the folders the owner opened, the newest first */
        struct proj *p = &proj[nproj];
        memset(p, 0, sizeof *p);
        strlcpy(p->id, kp_gt(&r, 400, 0), sizeof p->id);
        strlcpy(p->name, kp_gt(&r, 400, 0), sizeof p->name);
        strlcpy(p->path, kp_gt(&r, 400, 0), sizeof p->path);
        p->folder = 1;
        if (!r.bad && p->id[0] && !proj_find(p->id)) nproj++;
    }
}

static void build_marks(void);
static void list_ended(struct answer *a) { (void)a; build_marks(); both_here(); }

static int builds[64], nbuilds;                              /* of the open project, from W_OPEN */
static void build_marks(void)
{
    const struct proj *p = proj_cur();
    prev_build = last_build = 0;
    for (int i = 0; p && i < nbuilds; i++) {
        if (builds[i] > prev_build && builds[i] < p->build) prev_build = builds[i];
        if (builds[i] > last_build && builds[i] > p->build) last_build = builds[i];
    }
}

static void open_line(struct answer *a, const char *l)       /* "progress 40 Unpacking": only for DeviOS's source, the first time */
{
    char *t;
    (void)a;
    if (strncmp(l, "progress ", 9)) return;
    int pct = (int)kstrtol(l + 9, &t, 10);
    while (*t == ' ') t++;
    ksnprintf(loading, sizeof loading, "%.80s: %d%%", *t ? t : "Getting the source ready", pct);
    view_dirty = 1;
}

static void open_lines(const char *t)                        /* "file NAME SIZE", "build N" */
{
    for (const char *l = t, *e; *l; l = *e ? e + 1 : e) {
        e = strchr(l, '\n');
        if (!e) e = l + strlen(l);
        if (!strncmp(l, "build ", 6) && nbuilds < (int)KARRAY_SIZE(builds)) builds[nbuilds++] = (int)kstrtol(l + 6, 0, 10);
        if (strncmp(l, "file ", 5) || nfiles == (int)KARRAY_SIZE(files)) continue;
        const char *z = e;
        while (z > l + 5 && *z != ' ') z--;
        if (z == l + 5) z = e;                               /* no size behind it */
        strlcpy(files[nfiles].name, l + 5, KMIN((size_t)(z - l - 5) + 1, sizeof files[0].name));
        files[nfiles++].size = *z == ' ' ? (int)kstrtol(z + 1, 0, 10) : 0;
    }
}

static void remember(void);
void proj_remember(void) { remember(); }
static void remember(void)
{
    char f[128];
    ksnprintf(f, sizeof f, "%s/open", P.dir);
    vfs_write_all(f, proj_open_id, strlen(proj_open_id));
}

static void open_ended(struct answer *a)
{
    loading[0] = 0;
    nfiles = nbuilds = 0;
    for (int i = 0; i < 3; i++) open_lines(TEXT(a, i));
    if (a->lines.n) open_lines(a->lines.p);
    if (a->rc == -ENOENT && proj_open_id[0]) {               /* its folder is gone */
        klog(KLOG_WARN, "dv-builder: the open project is not there (%d)", a->rc);
        if (a->why[0]) view_say(a->why);
        proj_open_id[0] = 0;
        talk_switch("main");
        remember();
    }
    build_marks();
    klog(KLOG_INFO, "dv-builder: the project is open: %d files, %d builds", nfiles, nbuilds);
    if (!a->rc && proj_os()) os_refresh();
    both_here();
}

void proj_refresh(void (*then)(void))
{
    struct kp_w w = { 0 };
    if (then && nthen < (int)KARRAY_SIZE(thens)) thens[nthen++] = then;
    if (q_open) drop_answer(q_open);
    if (q_list) drop_answer(q_list);
    kp_t(&w, proj_open_id, -1);
    if ((q_open = ask_keeper(W_OPEN, &w, open_ended))) { q_open->mine = &q_open; q_open->line = open_line; }
    if ((q_list = ask_keeper(W_PROJECTS, 0, list_ended))) { q_list->mine = &q_list; q_list->part = list_came; }
    both_here();                                             /* neither could be asked: nobody waits for ever */
}

/* ------------------------------------------------------------ which one is open */
static void state_name(char *o, int cap) { if (proj_open_id[0]) ksnprintf(o, (size_t)cap, "project-%s", proj_open_id); else strlcpy(o, "main", (size_t)cap); }

void proj_known(const char *id)                              /* a new one: the list comes in a moment */
{
    if (!*id || proj_find(id) || nproj == (int)KARRAY_SIZE(proj)) return;
    struct proj *p = &proj[nproj++];
    memset(p, 0, sizeof *p);
    strlcpy(p->id, id, sizeof p->id);
    strlcpy(p->name, id, sizeof p->name);
    p->folder = !strncmp(id, "dir-", 4);                     /* the keeper's name for a folder the owner opened; the list says it for sure */
}

/* The loaded session goes to project id.  take 0: it begins clean there, its talk kept among the project's sessions (sess_renew_in).  take 1 (the model's
 * new_project, change_devios, open_folder): the session itself goes, with its talk; that talk's file takes a name of the new project */
void proj_open(const char *id, int take)
{
    char was[64], t[64];
    if (!strcmp(id, proj_open_id)) return;
    if (!take) { proj_known(id); sess_renew_in(id, 1); return; }
    strlcpy(was, talk_file, sizeof was);
    if (proj_os()) os_session_ends();                        /* the change it named stays DeviOS's; this session leaves it */
    strlcpy(proj_open_id, id, sizeof proj_open_id);
    proj_known(id);
    nfiles = nbuilds = 0;
    mend_later(0, 0, 0);
    sess_talk_name(id, t, sizeof t);
    strlcpy(talk_file, t, sizeof talk_file);
    talk_save(0);
    talk_moved(was, t);                                      /* the old file goes; what was older of it goes along */
    remember();
    proj_refresh(0);
    sess_refresh();
}

/* The owner's click on a project (the sidebars, /sessions, Open folder, New app): a clean session in it.  An empty one of it that is open is shown;
 * else this one takes it when nothing is in it; else a new one opens beside; with eight open this one begins again there, its talk kept */
void proj_pick(const char *id)
{
    if (!strcmp(id, proj_open_id)) { sess_refresh(); view_dirty = 1; return; }      /* it is open here: its sessions stand at the left */
    int e = sess_empty_of(id);
    if (e >= 0) { sess_show(e); return; }
    if (!nmsg && !talk_busy && !card_on()) { proj_open(id, 0); return; }
    proj_known(id);
    if (sess_count_open() < SESS_OPEN) { sess_add(id, 0); return; }
    if (talk_busy) { view_say("Eight sessions are open, and this one is still answering. Close one (its \xC3\x97), or wait for this one."); return; }
    proj_open(id, 0);
}

void proj_new_session(void)                                  /* "+ New session" at the shown project's sessions, Ctrl+P: a clean one in this project */
{
    char id[40];
    strlcpy(id, proj_open_id, sizeof id);
    if (win_chat) { cmds_new(); return; }
    if (!nmsg && !talk_busy) { sess_refresh(); return; }     /* this one is new already */
    int e = sess_empty_of(id);
    if (e >= 0) { sess_show(e); return; }
    if (sess_count_open() < SESS_OPEN) { sess_add(id, 0); return; }
    if (talk_busy) { view_say("Eight sessions are open, and this one is still answering. Close one (its \xC3\x97), or wait for this one."); return; }
    sess_renew_in(id, 1);
}

/* ------------------------------------------------------------ a folder of the owner's (W_FOLDER; the keeper's kp_folders.c) */
void proj_forget(const char *id)                             /* "Forget this folder": out of the list.  Its files and its sessions stay; opened again, they are there */
{
    const struct proj *p = proj_find(id);
    char name[64], t[200];
    if (!p || !p->folder) return;
    strlcpy(name, p->name, sizeof name);
    int o = sess_proj_open_in(id);
    if (o >= 0) { ksnprintf(t, sizeof t, "\"%.60s\" is open in %s. Close that session first, or pick another project there.", name, sess_label(o)[0] ? sess_label(o) : "another session"); view_say(t); return; }
    if (talk_busy || card_on()) { view_say("This session is still at work. Do it when the answer has ended, or press Esc twice first."); return; }
    struct kp_w w = { 0 };
    kp_u(&w, KD_FORGET);
    kp_t(&w, id, -1);
    if (!ask_keeper(W_FOLDER, &w, 0)) { view_say("The keeper takes no more questions now: try again in a moment."); return; }
    if (!strcmp(id, proj_open_id)) sess_renew(1);
    nproj = 0;
    proj_refresh(0);
    sess_refresh();
    ksnprintf(t, sizeof t, "\"%.60s\" is out of the list of projects. Its files and its sessions stay: open the folder again to go on with them.", name);
    view_say(t);
    klog(KLOG_INFO, "dv-builder: a folder left the list of projects");
}

/* ------------------------------------------------------------ deleting one ("also want to delete old projects I no longer want to use")
 * The owner's command or link only, never the model's.  The keeper asks on its card (W_CARD KC_DELETE, in Full mode too) and does its part: the app
 * out of Start as "Take out of Start" does (what the app saved for itself stays), its internet and its fence forgotten, the folder with its versions
 * moved to PROJECTS/.trash/ID-TIME.  Its answer names that folder; here the talks of the project go to TALKS/.trash/ID-TIME (project-ID.state, the
 * further ones project-ID~N, the old ones old-project-ID-TIME, each with its .older).  DeviOS has no trash of its own that brings a folder back
 * (Files' ~/.trash is a folder to look in), so both stay there 7 days, then each program erases its own (at its start and after a delete).
 * Never DeviOS itself or Just talk; not while another session has it open, while its app runs, or while this session answers */
#define TRASH_DAYS 7
static int talk_of(const char *name, const char *id)        /* a talk file of project id */
{
    char t[120];
    size_t l = strlen(name), n = strlen(id);
    if (l < 7 || l >= sizeof t || (strcmp(name + l - 6, ".state") && strcmp(name + l - 6, ".older"))) return 0;
    strlcpy(t, name, l - 6 + 1);
    const char *s = t;
    int old = !strncmp(s, "old-", 4);
    if (old) s += 4;
    if (strncmp(s, "project-", 8) || strncmp(s + 8, id, n)) return 0;
    s += 8 + n;
    if (old) {                                               /* old-project-ID-YYYYMMDDHHMMSS */
        if (*s++ != '-') return 0;
        for (int k = 0; k < 14; k++) if (!k_isdigit((uint8_t)*s++)) return 0;
        return !*s;
    }
    if (*s == '~') { s++; if (!k_isdigit((uint8_t)*s)) return 0; while (k_isdigit((uint8_t)*s)) s++; }
    return !*s;
}

static void trash_rm(const char *dir)                        /* a folder of the trash, files only in it */
{
    int err;
    char p[400];
    struct vfs_dirent de;
    vfs_file *d = vfs_open(dir, O_RDONLY, 0, &err);
    while (d && vfs_readdir(d, &de) > 0) {
        if (!strcmp(de.name, ".") || !strcmp(de.name, "..")) continue;
        ksnprintf(p, sizeof p, "%s/%s", dir, de.name);
        dv_unlink(p);
    }
    if (d) vfs_close(d);
    vfs_rmdir(dir);
}

void proj_trash_sweep(void)                                  /* talks of deleted projects that are older than TRASH_DAYS go for good */
{
    int err, gone = 0;
    char t[200], dirs[16][80];
    int nd = 0;
    struct vfs_dirent de;
    long long now = (long long)clock_time();
    ksnprintf(t, sizeof t, "%s/.trash", P.dir);
    vfs_file *d = vfs_open(t, O_RDONLY, 0, &err);
    while (d && nd < 16 && vfs_readdir(d, &de) > 0) {
        const char *z = strrchr(de.name, '-');
        long long when = z ? (long long)kstrtol(z + 1, 0, 10) : 0;
        if (when > 0 && now - when > (long long)TRASH_DAYS * 86400) strlcpy(dirs[nd++], de.name, sizeof dirs[0]);
    }
    if (d) vfs_close(d);
    for (int i = 0; i < nd; i++) { ksnprintf(t, sizeof t, "%s/.trash/%s", P.dir, dirs[i]); trash_rm(t); gone++; }
    if (gone) klog(KLOG_INFO, "dv-builder: %d deleted project%s left the trash after %d days", gone, gone == 1 ? "" : "s", TRASH_DAYS);
}

static int trash_talks(const char *id, const char *folder)   /* the project's talks into TALKS/.trash/FOLDER; how many */
{
    int err, moved = 0, nn = 0;
    char to[200], from[200], (*names)[64] = kmalloc(200 * 64);
    struct vfs_dirent de;
    if (!names) return 0;
    vfs_file *d = vfs_open(P.dir, O_RDONLY, 0, &err);
    while (d && nn < 200 && vfs_readdir(d, &de) > 0) if (strlen(de.name) < 64 && talk_of(de.name, id)) strlcpy(names[nn++], de.name, 64);
    if (d) vfs_close(d);
    ksnprintf(to, sizeof to, "%s/.trash/%s", P.dir, folder);
    if (nn && vfs_mkdir_p(to, 0700)) { kmfree(names); return -1; }
    for (int i = 0; i < nn; i++) {
        ksnprintf(from, sizeof from, "%s/%s", P.dir, names[i]);
        ksnprintf(to, sizeof to, "%s/.trash/%s/%s", P.dir, folder, names[i]);
        if (!dv_rename(from, to)) { moved++; talk_gone(names[i]); }      /* not back from the account's copy */
    }
    kmfree(names);
    return moved;
}

static void deleted(struct answer *a)
{
    char id[40], folder[80], name[100];
    strlcpy(id, a->keep.p ? a->keep.p : "", sizeof id);
    strlcpy(name, a->name, sizeof name);
    if (a->rc) {
        if (a->rc == -EACCES || a->rc == -ETIMEDOUT || a->rc == -ECANCELED) view_say(a->rc == -EACCES ? "Not deleted: you said no." : "Not deleted.");
        else if (a->rc == -EPERM && !a->why[0]) view_say("This DeviBuilder's keeper cannot delete projects yet: that comes with an update of DeviOS.");
        else view_say(a->why[0] ? a->why : "The project could not be deleted.");
        return;
    }
    strlcpy(folder, TEXT(a, 0), sizeof folder);
    if (!folder[0] || strchr(folder, '/') || folder[0] == '.') ksnprintf(folder, sizeof folder, "%s-%lld", id, (long long)clock_time());
    int was = sess_now;
    for (int i = 0; i < SESS_OPEN; i++) {                    /* a session that has it: it begins again, its talk is not kept here */
        if (!sess_on(i)) continue;
        sess_use(i);
        if (!strcmp(proj_open_id, id)) sess_renew(0);
    }
    sess_use(sess_on(was) ? was : sess_shown);
    int n = trash_talks(id, folder);
    sess_refresh();
    proj_trash_sweep();
    nproj = 0;
    proj_refresh(0);
    sess_refresh();
    char t[300];
    ksnprintf(t, sizeof t, "\"%.80s\" is deleted. Its folder and its talks are kept %d days in DeviBuilder's trash, then they are erased.", name, TRASH_DAYS);
    view_say(t);
    klog(KLOG_INFO, "dv-builder: a project was deleted (%d talk files to the trash)", n < 0 ? 0 : n);
}

void proj_delete(const char *id)                             /* the owner's: the keeper's card asks first */
{
    const struct proj *p = proj_find(id);
    char t[200];
    if (!id[0] || !strcmp(id, DEVIOS) || !p) { view_say("DeviOS itself and Just talk are never deleted."); return; }
    int o = sess_proj_open_in(id);
    if (o >= 0) { ksnprintf(t, sizeof t, "\"%.60s\" is open in %s. Close that session first, or pick another project there.", p->name, sess_label(o)[0] ? sess_label(o) : "another session"); view_say(t); return; }
    if (talk_busy || card_on()) { view_say("This session is still at work. Delete it when the answer has ended, or press Esc twice first."); return; }
    if (!strcmp(id, proj_open_id) && app_runs()) { ksnprintf(t, sizeof t, "\"%.60s\" is running. Close it first (Close it, above the talk), then delete it.", p->name); view_say(t); return; }
    struct kp_w w = { 0 };
    kp_u(&w, KC_DELETE);
    kp_t(&w, id, -1);
    struct answer *a = ask_keeper(W_CARD, &w, deleted);
    if (!a) { view_say("The keeper takes no more questions now: try again in a moment."); return; }
    sb_put(&a->keep, id, -1);
    ask_change(a, p->name);
    klog(KLOG_INFO, "dv-builder: the owner asks to delete a project");
}

void proj_start(void)                                        /* its talk; what is in it is asked for once the window is up */
{
    char f[128], *d = 0, id[40];
    size_t n = 0;
    proj_trash_sweep();
    if (sess_first(f, 64) && talk_proj(f, id)) {             /* the session that was shown last (bld_sess.c); the others come with sess_restore() */
        strlcpy(proj_open_id, id, sizeof proj_open_id);
        strlcpy(talk_file, f, sizeof talk_file);
        talk_load();
        return;
    }
    ksnprintf(f, sizeof f, "%s/open", P.dir);
    if (!vfs_read_all(f, (void **)&d, &n, 100) && d) {
        char id[40], t[40];
        strlcpy(t, d, KMIN(n + 1, sizeof t));
        if (proj_id(t, id) && !strcmp(t, id)) strlcpy(proj_open_id, id, sizeof proj_open_id);
    }
    kmfree(d);
    state_name(talk_file, sizeof talk_file);
    talk_load();
}

void proj_vars(varfn v) { SV(proj_open_id); SV(prev_build); SV(last_build); SV(files); SV(nfiles); SV(loading); SV(q_open); SV(q_list); SV(thens); SV(nthen); SV(builds); SV(nbuilds); }                 /* what is each session's own (bld_sess.c) */
