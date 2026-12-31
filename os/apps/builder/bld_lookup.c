/* bld_lookup.c -- the model's lookups about the computer (builder.h).  Each is one line of the table: its name in bld_spec.c, what the keeper
 * is asked (KF_*, apps/keeper/keeper.h), and the words of its small line in the talk.  They only read, and what is private never comes here:
 * the keeper keeps it back. */
#include "builder.h"

static const struct lookup {
    const char *name;
    int kf;
    const char *arg;                                         /* the argument that says what about: "word", "path"; 0 none */
    const char *line;                                        /* the talk's line; %s: that argument */
    const char *line_all;                                    /* the same without the argument */
    const char *title;                                       /* of what a click on the line shows; 0: nothing to show */
} table[] = {
    { "system_log",         KF_LOG,      "word", "Looked at the system log for \"%.60s\"",         "Looked at the system log", 0 },
    { "system_numbers",     KF_NUMBERS,  0,      0,                                                "Looked at the computer's numbers", 0 },
    { "running_programs",   KF_PROGRAMS, 0,      0,                                                "Looked at the running programs", 0 },
    { "disk_use",           KF_DISKS,    0,      0,                                                "Looked at the disk space", 0 },
    { "installed_packages", KF_PACKAGES, "word", "Looked at the installed packages for \"%.60s\"", "Looked at the installed packages", 0 },
    { "list_folder",        KF_FOLDER,   "path", "Looked into the folder %.200s",                  "Looked into a folder", 0 },
    { "read_text_file",     KF_FILE,     "path", "Read %.200s",                                    "Read a file", 0 },
    { "find_program",       KF_FIND,     "word", "Looked for a program: \"%.48s\"",                "Looked for a program without a name", "What was found" },
    { "largest_files",      KF_LARGEST,  "path", "Looked for what takes the most space",           "Looked for what takes the most space", "What takes the most space" },
    { "diagnose",           KF_DIAG,     "what", "Looked at DeviOS's %.60s",                       "Looked at DeviOS's own figures", "What DeviOS says" },
    { "watch_log",          KF_WATCH,    "word", "Watched the system log for \"%.60s\"",           "Watched the system log", "What came in the log" },
};

static const struct lookup *lookup_of(const char *name)
{
    for (int i = 0; i < (int)KARRAY_SIZE(table); i++) if (!strcmp(table[i].name, name)) return &table[i];
    return 0;
}

/* the line when it did not work */
static void line_no(struct msg *m, const struct lookup *t, const char *what, int rc)
{
    if (t->kf == KF_FOLDER) set_text(m, rc == -EACCES ? "Did not look into the folder %.200s: it may be private" : "Could not open the folder %.200s", what);
    else if (t->kf == KF_FILE) set_text(m, rc == -EACCES ? "Did not read %.200s: it may be private" : "Could not read %.200s", what);
    else if (t->kf == KF_LARGEST) set_text(m, "Did not look for what takes the most space");
    else if (t->kf == KF_DIAG) set_text(m, "Could not look at DeviOS's %.60s", what);
}

static int in_vain(const struct lookup *t, const struct answer *a)       /* it worked, but there is nothing */
{
    const char *r = TEXT(a, 0);
    return a->rc || (t->kf == KF_LOG && !strcmp(r, "(nothing)\n")) || (t->kf == KF_PACKAGES && !strncmp(r, "(0 packages", 11)) ||
           (t->kf == KF_FIND && !strncmp(r, "None of DeviOS's own", 20) && !strstr(r, "(install_program with this name and")) ||
           (t->kf == KF_WATCH && !strncmp(r, "Nothing with", 12));
}

static void ended(struct answer *a)
{
    struct msg *m = talk_tool();
    const struct lookup *t = m ? lookup_of(m->lk->name) : 0;
    if (!t) return;
    sb_put(&m->lk->res, a->text[0].n ? TEXT(a, 0) : a->why, -1);
    if (!m->lk->res.n) sb_put(&m->lk->res, a->rc ? "It did not work." : "(nothing)", -1);
    m->lk->vain = in_vain(t, a);
    if (a->rc) line_no(m, t, a->name, a->rc);
    if (t->title && !a->rc) show(m->lk, t->title, m->lk->res.p, m->lk->res.n);
    talk_tool_done();
}

int tool_lookup(struct msg *m)
{
    const struct lookup *t = lookup_of(m->lk->name);
    struct sb what = { 0 };
    struct kp_w w = { 0 };
    const char *a = m->lk->args.p, *e = a + m->lk->args.n, *b = js_get(a, e, "problems_only");
    if (t->arg) arg_text(m->lk, t->arg, &what);
    long num = t->kf == KF_WATCH ? KCLAMP(arg_num(m->lk, "minutes", 5), 1L, 30L) : KCLAMP(arg_num(m->lk, "lines", 80), 1L, 400L);
    if (t->kf == KF_DIAG && arg_num(m->lk, "pid", 0) > 0) sb_fmt(&what, " %ld", arg_num(m->lk, "pid", 0));      /* the keeper takes "NAME PID" */
    if (what.n) set_text(m, t->line, what.p);
    else set_text(m, "%s", t->line_all);
    kp_u(&w, (uint32_t)t->kf);
    kp_t(&w, what.p ? what.p : "", what.n);
    kp_u(&w, (uint32_t)num);
    kp_u(&w, b && *b == 't');
    struct answer *q = ask_tool(W_FACT, &w, ended);
    if (q) strlcpy(q->name, what.p ? what.p : "", sizeof q->name);
    sb_free(&what);
    return q ? 1 : tool_no(m, "It could not be looked up", "The keeper takes no more questions now: try again in a moment.");
}
