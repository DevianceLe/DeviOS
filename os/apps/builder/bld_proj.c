/* bld_proj.c -- the projects (builder.h): which there are, and which one is open.  Each is a folder in /home/user/Projects that only the keeper
 * reaches; it says what is there (K_PROJECTS), and W_OPEN says which one all other questions are about.  Every project has a conversation of
 * its own (project-NAME.state), and "Just talk" is the one without a project.  One project is DeviOS itself (bld_changes.c).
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

void proj_open(const char *id, int take)
{
    char f[64];
    if (!strcmp(id, proj_open_id)) return;
    if (!take) { talk_stop(); card_drop(); talk_save(0); }
    else {                                                   /* the talk goes along; where it was stays what stood before the owner's last words */
        int all = nmsg;
        while (nmsg > 0 && msgs[--nmsg].who != W_YOU) { }
        talk_save(0);
        nmsg = all;
    }
    strlcpy(proj_open_id, id, sizeof proj_open_id);
    if (*id && !proj_find(id) && nproj < (int)KARRAY_SIZE(proj)) {   /* a new one: the list comes in a moment */
        struct proj *p = &proj[nproj++];
        memset(p, 0, sizeof *p);
        strlcpy(p->id, id, sizeof p->id);
        strlcpy(p->name, id, sizeof p->name);
    }
    nfiles = nbuilds = 0;
    mend_later(0, 0, 0);
    state_name(f, sizeof f);
    if (take) { strlcpy(talk_file, f, sizeof talk_file); talk_save(0); }
    else talk_switch(f);
    remember();
    proj_refresh(0);
}

void proj_start(void)                                        /* its talk; what is in it is asked for once the window is up */
{
    char f[128], *d = 0;
    size_t n = 0;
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
