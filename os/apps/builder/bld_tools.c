/* bld_tools.c -- the model's tools: from a name to the function that does it (builder.h).  Nothing happens for a name that is not in the table
 * and not one of the administrative actions, and none of these functions can do anything by itself: each asks the keeper.
 *
 * A tool gets the message of its call: m->lk->args has the arguments (arg_text, arg_num), m->lk->res takes the answer for the model, set_text()
 * the small line for the owner.  It returns 0 when the answer is there, 1 when it comes later: then talk_tool_done() ends it. */
#include "builder.h"

/* ------------------------------------------------------------ small things all tools need */
struct msg *line_add(const char *title, const char *fmt, ...)
{
    char b[600];
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    kvsnprintf(b, sizeof b, fmt, ap);
    __builtin_va_end(ap);
    struct msg *m = msg_add(W_LOOK, b, -1);
    if (title && (m->lk = kzalloc(sizeof *m->lk))) strlcpy(m->lk->title, title, sizeof m->lk->title);
    return m;
}

void set_text(struct msg *m, const char *fmt, ...)
{
    char b[600];
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    kvsnprintf(b, sizeof b, fmt, ap);
    __builtin_va_end(ap);
    sb_free(&m->t);
    sb_put(&m->t, b, -1);
    view_dirty = 1;
}

void show(struct look *k, const char *title, const char *p, int n)
{
    if (!k) return;
    strlcpy(k->title, title, sizeof k->title);
    sb_free(&k->show);
    sb_put(&k->show, p ? p : "", n);
}

void arg_text(const struct look *k, const char *key, struct sb *o)
{
    const char *a = k->args.p, *e = a + k->args.n;
    js_str(js_get(a, e, key), e, o);
}
long arg_num(const struct look *k, const char *key, long dflt)
{
    const char *a = k->args.p, *e = a + k->args.n;
    return js_int(js_get(a, e, key), e, dflt);
}

int tool_no(struct msg *m, const char *line, const char *why)
{
    call_no(m->lk, why);
    if (*line) set_text(m, "%s", line);
    return 0;
}

/* ------------------------------------------------------------ the tools that end in a card of the keeper's (bld_ask.c) */
static int tool_new(struct msg *m)
{
    const struct proj *p = proj_cur();
    struct sb s = { 0 }, kind = { 0 };
    char id[40], base[40], name[100];
    int r = 0;
    arg_text(m->lk, "name", &s);
    arg_text(m->lk, "kind", &kind);
    strlcpy(name, s.p ? s.p : "", sizeof name);
    if (!proj_id(name, id)) tool_no(m, "No new project: it has no name", "The name needs at least one letter from a to z.");
    else if (p && !strcmp(p->id, id)) {
        set_text(m, "The project %s is open already", id);
        sb_fmt(&m->lk->res, "The project \"%s\" is open already: write its files now.", id);
        m->lk->vain = 1;
    } else {                                                 /* a name that is taken gets a number: the owner sees it on the card */
        strlcpy(base, id, sizeof base);
        base[21] = 0;
        for (int l = (int)strlen(base); l && base[l - 1] == '-'; l--) base[l - 1] = 0;
        for (int j = 2; proj_find(id) && j < 100; j++) {
            ksnprintf(id, sizeof id, "%s-%d", base, j);
            ksnprintf(name, sizeof name, "%.59s %d", s.p, j);
        }
        struct sb c = { 0 };
        sb_fmt(&c, "appkit new %s", id);
        if (kind.n && !strcmp(kind.p, "python")) sb_put(&c, " --python", -1);
        else { sb_put(&c, " --name", -1); steps_arg(&c, name); }
        steps_cmd_text(m, c.p, c.n);
        sb_free(&c);
        r = ask_new(m, name, kind.n && !strcmp(kind.p, "python"));
    }
    sb_free(&s);
    sb_free(&kind);
    return r;
}

static int card(struct msg *m, int kc, const struct proj *p)
{
    return ask_card(kc, p->id, p->name, 1) ? 1 : tool_no(m, "Not done", "The keeper takes no more questions now: try again in a moment.");
}

static int tool_add(struct msg *m)
{
    const struct proj *p = proj_cur();
    if (!p->build) { set_text(m, "%s is not built yet", p->name); return tool_no(m, "", "There is no build that works yet."); }
    set_text(m, "Add %s to Start", p->name);
    return card(m, KC_ADD, p);
}

static int tool_internet(struct msg *m)
{
    const struct proj *p = proj_cur();
    set_text(m, p->net ? "%s may use the internet already" : "Let %s use the internet", p->name);
    return p->net ? tool_no(m, "", "It may already.") : card(m, KC_NET, p);
}

static int tool_outside(struct msg *m)
{
    const struct proj *p = proj_cur();
    struct sb why = { 0 };
    arg_text(m->lk, "why", &why);
    if (why.n > 500) { int k = 500; while (k > 0 && ((uint8_t)why.p[k] & 0xC0) == 0x80) k--; why.p[k] = 0; why.n = k; }      /* the keeper takes 600 bytes */
    set_text(m, p->out ? "%s runs outside the fence already" : "Let %s run outside the fence", p->name);
    int r = p->out ? tool_no(m, "", "It does already.") : ask_out(p->id, p->name, 1, why.p ? why.p : "") ? 1 : tool_no(m, "Not done", "The keeper takes no more questions now: try again in a moment.");
    sb_free(&why);
    return r;
}

static int tool_remove(struct msg *m)
{
    struct sb s = { 0 };
    arg_text(m->lk, "name", &s);
    const struct proj *p = s.n ? proj_find(s.p) : proj_cur();
    sb_free(&s);
    if (!p || !p->start) return tool_no(m, "It is not in Start", "No app of that name was added to Start here.");
    set_text(m, "Take %s out of Start", p->name);
    return card(m, KC_REMOVE, p);
}

/* ------------------------------------------------------------ the table */
enum { ALWAYS, PROJECT, APP, OS };                           /* what has to be open: nothing, any project, an app's, DeviOS */
static const struct { const char *name; int (*run)(struct msg *m); int needs; } table[] = {
    { "system_log", tool_lookup, ALWAYS },       { "system_numbers", tool_lookup, ALWAYS },   { "running_programs", tool_lookup, ALWAYS },
    { "disk_use", tool_lookup, ALWAYS },         { "installed_packages", tool_lookup, ALWAYS }, { "find_program", tool_lookup, ALWAYS },
    { "largest_files", tool_lookup, ALWAYS },    { "list_folder", tool_lookup, ALWAYS },      { "read_text_file", tool_lookup, ALWAYS },
    { "diagnose", tool_lookup, ALWAYS },         { "watch_log", tool_lookup, ALWAYS },
    { "change_devios", tool_devios, ALWAYS },   { "new_project", tool_new, ALWAYS },         { "kit_lookup", tool_kit, ALWAYS },          { "remove_from_start", tool_remove, ALWAYS },
    { "write_source", tool_write, PROJECT },     { "edit_source", tool_edit, PROJECT },       { "read_source", tool_read, PROJECT },
    { "search_source", tool_search, PROJECT },   { "build", tool_build, PROJECT },
    { "look_at_app", tool_look, APP },           { "start_app", tool_start, APP },            { "stop_app", tool_stop, APP },
    { "app_output", tool_output, APP },          { "go_back", tool_back, APP },               { "add_to_start", tool_add, APP },
    { "ask_internet", tool_internet, APP },       { "ask_outside_fence", tool_outside, APP },
    { "name_change", tool_name_change, OS },     { "look_at_program", tool_look, OS },        { "offer_change", tool_offer, OS },
    { "what_changed", tool_diff, OS },
    { "take_back", tool_take_back, OS },         { "bring_over", tool_bring, OS },
    { "todo_write", tool_todo, ALWAYS },         { "open_folder", tool_open_folder, ALWAYS },
};

static int writes(const char *name)                          /* it changes the project: a claim first (bld_sess.c) */
{
    static const char *const w[] = { "write_source", "edit_source", "name_change", "offer_change", "take_back", "bring_over", 0 };
    for (int i = 0; w[i]; i++) if (!strcmp(name, w[i])) return 1;
    return proj_os() && !strcmp(name, "build");
}

static int run(struct msg *m)
{
    const char *name = m->lk->name;
    int i = 0, n = (int)KARRAY_SIZE(table);
    if (win_chat && !act_known(name)) return tool_no(m, "Not done", "The Help chat has only its few actions. Say kindly that the owner can do this.");
    if (act_known(name) && talk_agent) return tool_no(m, "Plan: no action now", "Not done: PLAN mode only reads and proposes. Say what this action would do; the owner presses Tab for BUILD to have it done.");
    if (act_known(name)) return ask_action(m);
    while (i < n && strcmp(table[i].name, name)) i++;
    if (i == n) return tool_no(m, "Asked for something DeviBuilder can't look up", "There is no such lookup, only the tools of the list.");
    if (talk_agent && !steps_readonly(name)) {               /* Plan: it only reads and proposes */
        char l[100];
        ksnprintf(l, sizeof l, "Plan: %.60s was not called", name);
        return tool_no(m, l, "Not done: the owner has DeviBuilder in PLAN mode. Nothing may be written, built, started, installed or asked for now: only look "
                             "things up and read. Say what you would do, step by step, and which files you would change; the owner presses Tab for BUILD to have it done.");
    }
    int needs = table[i].needs;
    if (needs != ALWAYS && !proj_cur()) return tool_no(m, "No project is open", "No project is open. Call new_project first.");
    if (needs == OS && !proj_os()) return tool_no(m, "This is no change of DeviOS", "This works only in the project DeviOS: the owner opens it at the left.");
    if (needs == APP && proj_os()) return tool_no(m, "This is no app", "The project DeviOS is open, not an app: here you name a change, write, build and offer it.");
    if ((needs == APP || !strcmp(name, "build")) && proj_folder())
        return tool_no(m, "This is a folder of the owner's, no app", "The open project is a folder of the owner's, not an app made here: compile builds it (with the folder ., "
                          "or a file of it), run_command runs its own tools in it, like make or a script.");
    if (writes(name)) {                                      /* several sessions: one writes a file at a time; in DeviOS's tree one changes it at a time */
        struct sb f = { 0 };
        arg_text(m->lk, "file", &f);
        const char *who = sess_claim(f.p ? f.p : "");
        if (who) {
            char l[200], why[400];
            ksnprintf(l, sizeof l, "Waits: %s is changing %s", who, proj_os() ? "DeviOS" : f.p ? f.p : "it");
            ksnprintf(why, sizeof why, "Not done: another session of DeviBuilder (%s) is changing %s right now. Do something else first and try again in a "
                      "while, or tell the owner and ask what to do.", who, proj_os() ? "DeviOS's source" : "this file");
            sb_free(&f);
            return tool_no(m, l, why);
        }
        sb_free(&f);
    }
    steps_compose(m);
    return table[i].run(m);
}

int tools_run(struct msg *m) { return call_unclear(m) || call_again(m) ? 0 : run(m); }

int tools_most(void) { return proj_os() || proj_folder() ? 150 : proj_cur() ? 100 : 20; }       /* a small app takes 11 to 21, one with much in it 40 and more */

int tools_fold(const char *l)                                /* which of the small lines are lookups (1), and which came to nothing (2): many in a row are shown as one */
{
    static const char *const t[] = { "Looked up ", "Looked at the ", "Looked at what ", "Looked for ", "Looked into ", "Read ", "Could not read ", "Did not read ", "Could not open the folder ",
                                     "Did not look into ", "Did not look for ", "A step was not complete", "Not done any more", "Went round in circles", 0 };
    int i = 0;
    while (t[i] && strncmp(l, t[i], strlen(t[i]))) i++;
    return !t[i] ? 0 : t[i][0] == 'A' || t[i][0] == 'N' || t[i][0] == 'W' ? 2 : 1;
}

/* ------------------------------------------------------------ while one goes on */
void tools_stop(void)                                        /* Stop: the call that goes on ends */
{
    struct msg *m = talk_tool();
    const char *n = m && m->lk ? m->lk->name : "";
    if (card_on() || card_runs((char[8]){ 0 }, 8)) card_drop();
    else if (!strcmp(n, "build")) { set_text(m, "Building stopped"); if (proj_os()) os_build_stop(); }
    else if (!strncmp(n, "look_at_", 8)) set_text(m, "Stopped looking at it");
    else if (!strcmp(n, "find_program") || !strcmp(n, "largest_files") || !strcmp(n, "search_source")) set_text(m, "Stopped looking");
    run_stop();
    drop_tools();
}

static void writing(const char *args, int n, char *out, int cap)         /* the text comes in: which file, how many lines so far */
{
    struct sb f = { 0 };
    int l = 1;
    js_str(js_get(args, args + n, "file"), args + n, &f);
    for (int i = 0; i + 1 < n; i++) if (args[i] == '\\') { l += args[i + 1] == 'n'; i++; }
    if (l > 9) ksnprintf(out, (size_t)cap, "Writing %.60s, %d lines", f.n ? f.p : "", l);
    else ksnprintf(out, (size_t)cap, "Writing %.60s", f.n ? f.p : "");
    sb_free(&f);
}

int tools_doing(const char *name, const char *args, int n, char *out, int cap)       /* what goes on now, in words; 0: nothing to say */
{
    char w[100];
    struct msg *m = talk_tool();
    if (m && card_runs(w, sizeof w)) ksnprintf(out, (size_t)cap, "At work: %s", w);
    else if (m && card_on()) strlcpy(out, "Waiting for your click", (size_t)cap);
    else if (m && look_doing(out, cap)) { }
    else if (!strncmp(name, "look_at_", 8)) strlcpy(out, "Looking at it", (size_t)cap);
    else if (!strcmp(name, "write_source") || !strcmp(name, "edit_source")) writing(args, n, out, cap);
    else if (!strcmp(name, "build")) {
        if (m && proj_os() && os_build_at(out, cap)) return 1;
        strlcpy(out, build_waits() ? build_waits() : "Building", (size_t)cap);
    } else if (!strcmp(name, "start_app")) strlcpy(out, "Starting", (size_t)cap);
    else if (m && (!strcmp(name, "find_program") || !strcmp(name, "largest_files"))) strlcpy(out, "Looking for it", (size_t)cap);
    else return 0;
    return 1;
}

/* ------------------------------------------------------------ how things stand: goes along with the newest question */
void tools_now(struct sb *o)
{
    const struct proj *p = proj_cur();
    build_new_question();
    calls_new_question();
    round_new();
    undo_new_question();
    if (win_chat) return;                                    /* the Help chat: no projects, no DeviOS */
    if (talk_agent) sb_put(o, "[PLAN mode: the owner wants a plan, not changes. Only look things up and read; write, build, start, install and ask for nothing. "
                              "Answer with what you would do, step by step, and which files you would change. The owner switches to BUILD to have it done.] ", -1);
    if (p && proj_os()) { os_now(o); return; }
    if (!p) {
        sb_put(o, "[DeviBuilder: no project is open. Apps made here:", -1);
        int n = 0;
        for (int i = 0; i < nproj; i++) if (strcmp(proj[i].id, DEVIOS) && !proj[i].folder) { sb_fmt(o, " %s", proj[i].id); n++; }
        sb_put(o, n ? "" : " none", -1);
        sb_put(o, proj_find(DEVIOS) ? ". For a wish about DeviOS itself call change_devios" : "", -1);
        sb_put(o, ". For work in a folder of the owner's that they named, call open_folder]", -1);
        return;
    }
    if (p->folder) {                                         /* a folder the owner opened */
        sb_fmt(o, "[DeviBuilder: the project is the owner's folder %s (\"%s\"); at its top:", p->path[0] ? p->path : "(its path cannot be shown)", p->name);
        for (int i = 0; i < nfiles && i < 40; i++) sb_fmt(o, " %s", files[i].name);
        if (!nfiles) sb_put(o, " no files", -1);
        sb_put(o, "; list_folder with a folder of it (like src, or .) shows more. read_source, edit_source, write_source and search_source take names from the "
                  "folder on, like src/main.c; compile and run_command run in it]", -1);
        return;
    }
    sb_fmt(o, "[DeviBuilder: the project \"%s\" (%s) is open, %s; files:", p->id, p->name, p->python ? "Python" : "C");
    for (int i = 0; i < nfiles && i < 24; i++) sb_fmt(o, " %s", files[i].name);
    if (p->build) sb_fmt(o, "; build %d works", p->build);
    else sb_put(o, "; not built yet", -1);
    sb_fmt(o, "; the app %s; %s the Start menu; the internet is %s%s]", app_runs() ? "runs" : "does not run", p->start ? "in" : "not in", p->net ? "allowed" : "not allowed",
           p->out ? "; it runs outside the fence (the owner's choice)" : "");
}
