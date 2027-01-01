/* bld_steps.c -- how a call looks in the talk (builder.h; chatprog.step, drawn by chat_view.c): in the Terminal look one line, a glyph, the first word
 * bold, the rest dim, and for a file it wrote the lines in and out ("<- Changed main.c, line 40 +3 -1"); in the Window look a card with an icon of the
 * same kind and how it went.  Which tools Plan may call: those that only read.  The glyphs are in every font of DeviOS: arrows, Latin-1 and ASCII.
 * Below: what a step runs (its command, shown whole on it), its output while it runs, its time and exit. */
#include "builder.h"

#define RD "\xE2\x86\x92"                                    /* -> it reads */
#define WR "\xE2\x86\x90"                                    /* <- it writes */
#define GO "\xC2\xBB"                                        /* >> it starts or looks at a program */

static const struct { const char *tool, *glyph; int ro; } tools[] = {
    { "read_source", RD, 1 }, { "read_text_file", RD, 1 }, { "list_folder", RD, 1 }, { "system_log", RD, 1 }, { "system_numbers", RD, 1 },
    { "running_programs", RD, 1 }, { "disk_use", RD, 1 }, { "installed_packages", RD, 1 }, { "what_changed", RD, 1 }, { "app_output", "%", 1 },
    { "diagnose", RD, 1 }, { "watch_log", RD, 1 },
    { "search_source", "*", 1 }, { "find_program", "*", 1 }, { "largest_files", "*", 1 }, { "kit_lookup", "*", 1 },
    { "look_at_app", GO, 1 }, { "look_at_program", GO, 1 }, { "todo_write", "=", 1 },
    { "write_source", WR, 0 }, { "edit_source", WR, 0 }, { "build", "$", 0 }, { "go_back", "$", 0 }, { "start_app", GO, 0 }, { "stop_app", GO, 0 },
    { "new_project", "#", 0 }, { "change_devios", "#", 1 }, { "open_folder", "#", 1 }, { "name_change", "#", 0 }, { "offer_change", "#", 0 }, { "take_back", "#", 0 },
    { "bring_over", "#", 0 }, { "add_to_start", "?", 0 }, { "remove_from_start", "?", 0 }, { "ask_internet", "?", 0 }, { "ask_outside_fence", "?", 0 },
};

int steps_readonly(const char *tool)                         /* the administrative actions all change something: none of them */
{
    for (int i = 0; i < (int)KARRAY_SIZE(tools); i++) if (!strcmp(tools[i].tool, tool)) return tools[i].ro;
    return 0;
}

static int starts(const char *t, const char *w) { return !strncmp(t, w, strlen(w)); }

/* the line of a call restored after a restart has no tool any more: its first words tell */
static const char *by_words(const char *t)
{
    static const struct { const char *w, *g; } l[] = {
        { "Read", RD }, { "Looked at", RD }, { "Looked", "*" }, { "Wrote", WR }, { "Writing", WR }, { "Changed", WR }, { "Changing", WR },
        { "Built", "$" }, { "Building", "$" }, { "Back at", "$" }, { "Going back", "$" }, { "Started", GO }, { "Starting", GO }, { "Stopped", GO },
        { "To-do list", "=" }, { "Works on", "#" }, { "Put in", "#" }, { "Taken back", "#" }, { "Brought", "#" }, { "Take back", "#" }, { "Bring over", "#" },
    };
    for (int i = 0; i < (int)KARRAY_SIZE(l); i++) if (starts(t, l[i].w)) return l[i].g;
    return 0;
}

int steps_look(const struct msg *m, struct steplook *o)
{
    const char *t = m->t.p ? m->t.p : "", *g = 0, *sp;
    const struct look *k = m->lk;
    int bad = starts(t, "Did not") || starts(t, "Could not") || starts(t, "Not ") || starts(t, "No ") || starts(t, "Asked for something") ||
              starts(t, "The build did not") || starts(t, "Plan: ") || (k && (k->broken || (k->vain && !k->again)));
    for (int i = 0; k && !g && i < (int)KARRAY_SIZE(tools); i++) if (!strcmp(tools[i].tool, k->name)) g = tools[i].glyph;
    if (k && !g && act_known(k->name)) g = "$";              /* an administrative action: a command, in effect */
    if (!g) g = by_words(t);
    static const struct { const char *g; int icon; } ic[] = { { RD, VI_READ }, { WR, VI_EDIT }, { GO, VI_PLAY }, { "*", VI_SEARCH }, { "$", VI_TERMINAL },
                                                            { "%", VI_TERMINAL }, { "=", VI_LIST }, { "#", VI_FOLDER }, { "?", VI_SHIELD } };
    o->icon = VI_TERMINAL;
    for (int i = 0; g && i < (int)KARRAY_SIZE(ic); i++) if (!strcmp(ic[i].g, g)) o->icon = ic[i].icon;
    if (k && (!strcmp(k->name, "ask_internet"))) o->icon = VI_GLOBE;
    o->state = ST_DONE;
    o->colour = VC_ACCENT;
    if (starts(t, "Asks") || starts(t, "A new app")) { g = "?"; o->colour = VC_WARN; o->state = ST_ASKS; o->icon = VI_SHIELD; }
    else if (starts(t, "You said yes")) { g = "+"; o->colour = VC_OK; o->state = ST_YES; o->icon = VI_CHECK; }
    else if (starts(t, "At work")) { g = "+"; o->colour = VC_OK; }         /* the yes is given and it runs: the call's own icon, the check only when it is done */
    else if (bad) { g = "\xC3\x97"; o->colour = VC_BAD; o->state = ST_FAILED; }
    else if (!g) { g = "\xC2\xB7"; o->colour = VC_DIM; }
    strlcpy(o->glyph, g, sizeof o->glyph);
    sp = strchr(t, ' ');
    o->verb = sp ? (int)(sp - t) : (int)strlen(t);
    if (starts(t, "A new app") || starts(t, "You said yes")) o->verb = (int)(strchr(t, ':') ? strchr(t, ':') - t : o->verb);
    o->add = k && !bad ? k->add : 0;
    o->del = k && !bad ? k->del : 0;
    return 1;
}

static int lines(const char *p, int n)
{
    int l = 0;
    for (int i = 0; i < n; i++) l += p[i] == '\n';
    return l + (n > 0 && p[n - 1] != '\n');
}

/* A file goes from was to is: the lines in between what both begin and end with are what came in and what went out (no full diff: enough for "+3 -1") */
void steps_count(struct look *k, const char *a, int an, const char *b, int bn)
{
    int i = 0, ls = 0, j = 0, le = 0;
    if (!k) return;
    if (!a) an = 0;
    if (!b) bn = 0;
    while (i < an && i < bn && a[i] == b[i]) { if (a[i] == '\n') ls = i + 1; i++; }
    if (i == an && i == bn) { k->add = k->del = 0; return; }
    while (j < an - ls && j < bn - ls && a[an - 1 - j] == b[bn - 1 - j]) { if (a[an - 1 - j] == '\n') le = j; j++; }
    if (j == an - ls || j == bn - ls) le = j;                /* one is the other with lines put in or taken out */
    k->del = lines(a + ls, an - le - ls);
    k->add = lines(b + ls, bn - le - ls);
}

/* ------------------------------------------------------------ what a step runs (chat.h, struct msg: cmd, tail, t0, ms, code)
 * The window shows each command exactly; these functions fill it in.  The tools of the window's own compose it here from the call's arguments,
 * the same way the keeper starts the program (apps/keeper/kp_ask.c, kp_os.c); an administrative action gets its command from the keeper, from
 * the checked card (act_command, apps/actions/act_card.c), and its output while it runs.  The log never gets a command, a path or output:
 * steps_end() says what kind of step it was, its exit and its time. */

/* a value after a word like password, token or secret is shown as dots: "--password=abc" -> "--password=••••" */
static const char *secret_key(const char *p, const char *e)
{
    static const char *const w[] = { "password", "passwd", "passphrase", "pass", "psk", "token", "secret", "apikey", "api_key", "api-key", 0 };
    for (int i = 0; w[i]; i++) {
        size_t n = strlen(w[i]);
        if ((size_t)(e - p) >= n && !strncasecmp(p, w[i], n)) return p + n;
    }
    return 0;
}
static void mask(struct sb *o, const char *p, int n)
{
    int i = 0;
    while (i < n) {
        const char *k = (!i || !k_isalnum((uint8_t)p[i - 1])) && k_isalpha((uint8_t)p[i]) ? secret_key(p + i, p + n) : 0;
        if (!k) { sb_put(o, p + i, 1); i++; continue; }
        int w = (int)(k - p), v = -1;                         /* the rest of the word too: PASSWORD_FILE, password-file */
        while (w < n && (k_isalnum((uint8_t)p[w]) || p[w] == '_' || p[w] == '-')) w++;
        if (w < n && (p[w] == '=' || p[w] == ':')) { v = w + 1; while (p[w] == ':' && v < n && p[v] == ' ') v++; }
        else if (w < n && p[w] == ' ' && i && p[i - 1] == '-') { v = w + 1; while (v < n && p[v] == ' ') v++; }      /* --password VALUE */
        if (v < 0 || v >= n) { sb_put(o, p + i, w - i); i = w; continue; }
        int z = v;
        char q = p[z] == '\'' || p[z] == '"' ? p[z++] : 0;
        while (z < n && (q ? p[z] != q : p[z] != ' ' && p[z] != '\n' && p[z] != '\t' && p[z] != ';' && p[z] != '&' && p[z] != '|')) z++;
        if (q && z < n) z++;
        sb_put(o, p + i, v - i);
        if (z > v) sb_put(o, "\xE2\x80\xA2\xE2\x80\xA2\xE2\x80\xA2\xE2\x80\xA2", -1);
        i = z;
    }
}

void steps_mask(struct sb *o, const char *p, int n) { mask(o, p, n < 0 ? (int)strlen(p) : n); }

void steps_cmd_text(struct msg *m, const char *p, int n)
{
    if (!m) return;
    sb_free(&m->cmd);
    if (p && n) mask(&m->cmd, p, n);
    view_dirty = 1;
}

void steps_cmd(struct msg *m, const char *fmt, ...)
{
    char b[2048];
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    kvsnprintf(b, sizeof b, fmt, ap);
    __builtin_va_end(ap);
    steps_cmd_text(m, b, (int)strlen(b));
}

/* one argument as a shell would need it: plain, or in '...' */
void steps_arg(struct sb *o, const char *a)
{
    int plain = *a != 0;
    for (const char *p = a; *p; p++) if (!k_isalnum((uint8_t)*p) && !strchr("_@%+=:,./-", *p)) plain = 0;
    sb_put(o, " ", 1);
    if (plain) { sb_put(o, a, -1); return; }
    sb_put(o, "'", 1);
    for (const char *p = a; *p; p++) if (*p == '\'') sb_put(o, "'\\''", 4); else sb_put(o, p, 1);
    sb_put(o, "'", 1);
}

#define TAIL_KEEP 2048
static void tail_trim(struct sb *t)
{
    if (t->n <= 2 * TAIL_KEEP) return;
    int from = t->n - TAIL_KEEP;
    while (from < t->n && t->p[from - 1] != '\n') from++;
    if (from >= t->n) from = t->n - TAIL_KEEP;
    memmove(t->p, t->p + from, (size_t)(t->n - from) + 1);
    t->n -= from;
}

void steps_tail(const char *l)
{
    struct msg *m = talk_tool();
    if (!m || !m->cmd.n) return;
    sb_put(&m->tail, l, -1);
    sb_put(&m->tail, "\n", 1);
    tail_trim(&m->tail);
    view_dirty = 1;
}

static const char *kind_word(const struct msg *m)          /* what kind of step, for the log: a fixed word, never what it ran */
{
    static const struct { const char *tool, *w; } k[] = {
        { "run_command", "shell command" }, { "build", "build" }, { "go_back", "going back" }, { "start_app", "app start" }, { "stop_app", "app stop" },
        { "look_at_app", "look at an app" }, { "look_at_program", "look at a program" }, { "kit_lookup", "kit lookup" }, { "write_source", "file write" },
        { "edit_source", "file edit" }, { "new_project", "new project" }, { "add_to_start", "Start menu" }, { "remove_from_start", "Start menu" },
        { "ask_internet", "internet" }, { "ask_outside_fence", "fence" },
    };
    const char *n = m->lk ? m->lk->name : "";
    for (int i = 0; i < (int)KARRAY_SIZE(k); i++) if (!strcmp(k[i].tool, n)) return k[i].w;
    return act_known(n) ? "action" : "step";
}

void steps_end(struct msg *m)
{
    struct steplook s = { "", 0, 0, 0, 0, 0, ST_DONE };
    if (!m || !m->cmd.n) return;
    if (m->ms < 0 && m->t0) m->ms = (int)KMIN(clock_ms() - m->t0, (uint64_t)0x7FFFFFFF);
    sb_free(&m->tail);
    steps_look(m, &s);
    int ms = KMAX(m->ms, 0);
    if (m->code != CODE_NONE) klog(KLOG_INFO, "dv-builder: step %d: %s, exit %d, %d.%d s", talk_steps() + 1, kind_word(m), m->code, ms / 1000, ms / 100 % 10);
    else klog(KLOG_INFO, "dv-builder: step %d: %s, %s, %d.%d s", talk_steps() + 1, kind_word(m), s.state == ST_FAILED ? "failed" : "finished", ms / 1000, ms / 100 % 10);
}

/* an action's lines from the keeper: "cmd TEXT" what it runs ("did TEXT": what it does to a file, no command line), "tail TEXT" the end of its output so far, "ran CODE MS" how it ended */
void steps_said(struct answer *a, const char *l)
{
    struct msg *m = a->tool ? talk_tool() : 0;
    if (!m) return;
    if (!strncmp(l, "cmd ", 4) || !strncmp(l, "did ", 4)) { steps_cmd_text(m, l + 4, (int)strlen(l + 4)); m->did = l[0] == 'd'; }
    else if (!strncmp(l, "tail ", 5)) { sb_free(&m->tail); sb_put(&m->tail, l + 5, -1); view_dirty = 1; }
    else if (!strncmp(l, "ran ", 4)) {
        char *q;
        m->code = (int)kstrtol(l + 4, &q, 10);
        m->ms = (int)kstrtol(q, 0, 10);
    }
}

/* the tools of the window's own: their command, from the call's arguments and the open project */
void steps_compose(struct msg *m)
{
    const struct proj *p = proj_cur();
    const char *n = m->lk->name, *id = p ? p->id : "";
    struct sb o = { 0 }, a = { 0 };
    if (!strcmp(n, "build")) {
        if (proj_os()) sb_put(&o, "appkit devios build", -1);
        else sb_fmt(&o, "appkit build %s", id);
    } else if (!strcmp(n, "go_back")) {
        long b = arg_num(m->lk, "build", 0);
        sb_fmt(&o, "appkit back %s", id);
        if (b > 0 && b < 1000000) sb_fmt(&o, " %ld", b);
    } else if (!strcmp(n, "start_app")) sb_fmt(&o, "appkit run %s%s", id, p && p->net ? " --net" : "");
    else if (!strcmp(n, "stop_app")) sb_fmt(&o, "kill -TERM (appkit run %s)", id);
    else if (!strcmp(n, "kit_lookup")) { arg_text(m->lk, "word", &a); sb_put(&o, "appkit lookup", -1); steps_arg(&o, a.p ? a.p : ""); }
    else if (!strcmp(n, "add_to_start") || !strcmp(n, "remove_from_start")) {
        arg_text(m->lk, "name", &a);
        const struct proj *q = a.n && n[0] == 'r' ? proj_find(a.p) : p;
        sb_fmt(&o, "appkit %s %s", n[0] == 'a' ? "add" : "remove", q ? q->id : a.p ? a.p : "");
    } else if (!strcmp(n, "ask_internet")) sb_fmt(&o, "write a new file %s/internet/%s", KP_DIR, id);
    else if (!strcmp(n, "ask_outside_fence")) sb_fmt(&o, "write a new file %s/%s", OWN_APPS_OUT, id);
    if (o.n) steps_cmd_text(m, o.p, o.n);
    sb_free(&o);
    sb_free(&a);
}
