/* tasks.c -- dv-tasks: the Task Manager's window, its pages and how programs are ended (tasks.h, docs/task-manager.md).
 *
 * Ending ("End task"): a program with windows is asked to close them, as its close button does; one without gets
 * SIGTERM, all its processes.  Processes it leaves behind get SIGTERM too.  When any is still there after five seconds
 * the user is asked, and only then they are killed.  A part of DeviOS ends only after a plain warning of what stops;
 * a service that the kernel keeps running is restarted instead (t_start.c). */
#include "tasks.h"

enum { P_PROGS, P_PERF, P_START, P_SERV, P_N };
static const char *const page_nm[P_N] = { "Programs", "Performance", "Starts by itself", "Services" };

ui_window *W;
static ui_widget *tabs, *find, *find_l, *b_show, *b_end, *b_kill;
static int page, list_x, list_y;
int svc_restart(const struct part *pt, int pid, char *why, size_t cap);     /* t_start.c */

void fmt_kb(char *b, size_t cap, uint64_t kb)
{
    if (kb < 1024) ksnprintf(b, cap, "%d KB", (int)kb);
    else if (kb < 1024 * 1024) ksnprintf(b, cap, "%d MB", (int)((kb + 512) >> 10));
    else { int t = (int)((kb * 10 + 524288) >> 20); ksnprintf(b, cap, "%d.%d GB", t / 10, t % 10); }
}
void fmt_rate(char *b, size_t cap, uint64_t v)
{
    if (!v) strlcpy(b, "0", cap);
    else if (v < 1024 * 1024) ksnprintf(b, cap, "%d KB/s", (int)((v + 1023) >> 10));
    else { int t = (int)((v * 10) >> 20); ksnprintf(b, cap, t < 100 ? "%d.%d MB/s" : "%d MB/s", t / 10, t % 10); }
}
void fmt_pm(char *b, size_t cap, int pm)
{
    if (pm && pm < 100) ksnprintf(b, cap, "%d.%d %%", pm / 10, pm % 10);
    else ksnprintf(b, cap, "%d %%", (pm + 5) / 10);
}

/* ------------------------------------------------------------ ending */
#define MEMB MAXP
struct ending {
    int root, pid, sent, n;              /* pid: one process of the program, else 0 */
    uint64_t t0;
    struct { int pid; uint64_t start; } m[MEMB];         /* its processes when it was asked: they no longer stand together once the first is gone */
    char name[64];
};
static struct ending ends[16];
static int nends, ask_root, ask_pid, asking;             /* asking: whether to kill ask_root is an open question */
static struct { int root, pid; } asked[64];              /* what each question is about: two can be open at a time */
static int ask_cmd(int cmd, int root, int pid)
{
    static int n;
    n = (n + 1) % (int)KARRAY_SIZE(asked);
    asked[n].root = root;
    asked[n].pid = pid;
    return cmd + 16 * n;
}

static struct proc *proc_of(int pid)
{
    for (int i = 0; i < now->n; i++) if (now->p[i].pid == pid) return &now->p[i];
    return 0;
}
const char *end_state(int root)
{
    for (int i = 0; i < nends; i++) if (ends[i].root == root && !ends[i].pid) return "Closing" DOTS;
    return 0;
}
static struct ending *end_find(int root, int pid)
{
    for (int i = 0; i < nends; i++) if (ends[i].root == root && ends[i].pid == pid) return &ends[i];
    return 0;
}
static void end_drop(struct ending *e)
{
    int i = (int)(e - ends);
    memmove(&ends[i], &ends[i + 1], sizeof ends[0] * (size_t)(--nends - i));
}

static struct proc *memb(const struct ending *e, int i)    /* one that still runs, else 0 */
{
    struct proc *p = proc_of(e->m[i].pid);
    return p && p->start == e->m[i].start ? p : 0;
}
/* A program of the session manager ends through it: it must not take the end for a crash and start it again. */
static void sig_all(struct ending *e, int sig)
{
    for (int i = 0; i < e->n; i++) {
        struct proc *p = memb(e, i);
        if (!p) continue;
        const struct part *pt = part_of(p);
        if (pt && (pt->daemon == SV_KEPT || pt->daemon == SV_NET) && sig == 15) {      /* a service: restarted, and counted */
            char why[200];
            if (svc_restart(pt, p->pid, why, sizeof why) < 0) klog(KLOG_INFO, "tasks: %s not restarted", pt->exe);
            continue;
        }
        if (p->inst >= 0 && pt) {                        /* the taskbar: ended alone it would stay away */
            char o[128];
            const char *av[2] = { "restart", now->inst[p->inst].id };
            int r = session_cmd(av, 2, o, sizeof o);     /* answered when it is back: we do not wait for that */
            klog(KLOG_INFO, "tasks: restart %s: %d", av[1], r);
            continue;
        }
        if (p->inst >= 0) {
            char pid[16], sg[8], o[128];
            const char *av[3] = { "end", pid, sg };
            ksnprintf(pid, sizeof pid, "%d", p->pid);
            ksnprintf(sg, sizeof sg, "%d", sig);
            if (!session_cmd(av, 3, o, sizeof o)) continue;
        }
        dv_kill(p->pid, sig);
    }
}

static void end_add(struct ending *e, struct group *g)        /* the processes of g it does not have yet */
{
    for (int i = 0; i < now->n && e->n < MEMB; i++) {
        int k = 0;
        if (&grp[gof[i]] != g) continue;
        while (k < e->n && e->m[k].pid != now->p[i].pid) k++;
        if (k < e->n) continue;
        e->m[e->n].pid = now->p[i].pid;
        e->m[e->n++].start = now->p[i].start;
    }
}

/* a compositor without dv_tasks_v1: the session manager asks the windows, when only one such program runs */
static int quit_by_session(struct group *g)
{
    char o[128];
    int same = 0;
    if (comp_there || g->part || g->inst < 0) return 0;
    const char *av[2] = { "quit", now->inst[g->inst].id };
    for (int i = 0; i < now->ninst; i++) same += !strcmp(now->inst[i].id, av[1]);
    return same == 1 && !session_cmd(av, 2, o, sizeof o) && !strncmp(o, "asked ", 6) && o[6] != '0';
}

static void end_begin(int root, int pid, int hard)
{
    struct group *g = group_of(root);
    struct proc *p = proc_of(pid ? pid : root);
    if (!g || !p) return;
    if (p->pid == (int)dv_getpid()) { ui_window_close(W); return; }
    if (pid == root) pid = 0;
    struct ending *e = end_find(root, pid);
    if (!e && nends < (int)KARRAY_SIZE(ends)) e = &ends[nends++];
    if (!e) return;
    memset(e, 0, sizeof *e);
    e->root = root;
    e->pid = pid;
    e->t0 = clock_ms();
    e->m[0].pid = p->pid;
    e->m[0].start = p->start;
    e->n = 1;
    if (!pid) end_add(e, g);
    strlcpy(e->name, g->name, sizeof e->name);
    int w = 0;
    if (pid || hard) sig_all(e, hard ? 9 : 15);
    else {
        for (int i = 0; i < nwins && !g->part; i++) {
            struct proc *q = wins[i].pid ? proc_of(wins[i].pid) : 0;
            if (q && &grp[gof[q - now->p]] == g) { comp_close(wins[i].h); w++; }
        }
        if (!w && quit_by_session(g)) w = e->sent = 1;
        if (!w) { sig_all(e, 15); e->sent = 1; }
    }
    klog(KLOG_INFO, "tasks: %s %s", hard ? "ends at once:" : w ? "asked to close:" : "asked to end:", e->name);
    progs_refresh();
    sample_soon();
}

/* kind: C_END asks first, C_KILL at once.  A part of the system: refused, or said what will happen */
static void end_ask(int hard)
{
    static const char *const ok[1] = { "OK" }, *const yn[2] = { "Cancel", "End it" }, *const kn[2] = { "End at once", "Cancel" };
    int root, pid;
    uint32_t win;
    char t[500], m[80];
    progs_sel(&root, &pid, &win);
    struct group *g = group_of(root);
    if (!g) return;
    if (g->part && (g->part->daemon == SV_KEPT || g->part->daemon == SV_NET) && !g->part->refuse) {
        char why[200];
        struct proc *q = proc_of(root);
        if (q && svc_restart(g->part, 0, why, sizeof why) < 0) {      /* only asks whether it may: a restart would be one too many */
            ui_message_box(W, "Not now", why, UI_ICON_INFO, ok, 1, 0);
            return;
        }
    }
    if (g->part && g->part->refuse) {
        ksnprintf(t, sizeof t, "%s is a part of DeviOS. %s", g->name, g->part->what);
        ui_message_box(W, "This one stays", t, UI_ICON_LOCK, ok, 1, 0);
        klog(KLOG_INFO, "tasks: refused to end %s", g->name);
        return;
    }
    if (g->part) {
        ksnprintf(m, sizeof m, "End %s?", g->name);
        ksnprintf(t, sizeof t, "This is a part of DeviOS. %s", g->part->what);
        if (pid && pid != root) ksnprintf(t, sizeof t, "This process is a part of %s, a part of DeviOS. %s", g->name, g->part->what);
        ui_message_box(W, m, t, UI_ICON_WARNING, yn, 2, ask_cmd(C_ASK_PART, root, pid));   /* Cancel first: Enter keeps it */
        klog(KLOG_INFO, "tasks: asks before ending %s", g->name);
        return;
    }
    if (hard) {
        ksnprintf(m, sizeof m, "End %s at once?", g->name);
        ui_message_box(W, m, "What is not saved in it is lost.", UI_ICON_WARNING, kn, 2, ask_cmd(C_ASK_NOW, root, pid));
        return;
    }
    end_begin(root, pid, 0);
}
void end_selected(void) { end_ask(0); }

static void ends_check(void)
{
    uint64_t t = clock_ms();
    for (int i = 0; i < nends; i++) {
        struct ending *e = &ends[i];
        struct group *g = memb(e, 0) ? group_of(e->root) : 0;
        int left = 0;
        if (g && !e->pid) end_add(e, g);                          /* started since */
        for (int k = 0; k < e->n; k++) left += memb(e, k) != 0;
        if (!left) {
            klog(KLOG_INFO, "tasks: ended %s", e->name);
            if (asking && ask_root == e->root && ask_pid == e->pid) asking = 0;
            end_drop(e);
            i--;
            continue;
        }
        if (!e->sent && (!g || (!g->nwin && t - e->t0 > 1500))) {       /* its windows are closed, but something of it runs on */
            sig_all(e, 15);
            e->sent = 1;
            e->t0 = t;
        }
        if (t - e->t0 < 5000 || asking) continue;
        static const char *const b[2] = { "End it now", "Leave it" };
        char m[96], s[300];
        ksnprintf(m, sizeof m, "%s has not closed", e->name);
        strlcpy(s, g && g->silent ? "It does not answer. End it now? What is not saved in it is lost."
                             : "It may be asking you something in its own window, such as whether to save. End it now? What is not saved in it is lost.", sizeof s);
        asking = 1;
        ask_root = e->root;
        ask_pid = e->pid;
        ui_message_box(W, m, s, UI_ICON_WARNING, b, 2, ask_cmd(C_ASK_KILL, e->root, e->pid));
        klog(KLOG_INFO, "tasks: has not closed: %s%s", e->name, g && g->silent ? " (not answering)" : "");
    }
    if (!nends) asking = 0;
}
static void kill_answer(int root, int pid, int yes)
{
    struct ending *e = end_find(root, pid);
    if (root == ask_root && pid == ask_pid) asking = 0;
    if (!e) return;
    if (yes) {
        sig_all(e, 9);
        e->sent = 1;
        e->t0 = clock_ms();
        klog(KLOG_INFO, "tasks: ends at once: %s", e->name);
        sample_soon();
        return;
    }
    end_drop(e);
    progs_refresh();
}

void show_selected(void)
{
    int root, pid;
    uint32_t win;
    progs_sel(&root, &pid, &win);
    struct group *g = group_of(root);
    if (win) { comp_show(win); return; }
    for (int i = 0; g && i < nwins; i++) {
        struct proc *q = wins[i].pid ? proc_of(wins[i].pid) : 0;
        if (q && &grp[gof[q - now->p]] == g && (!pid || pid == q->pid)) { comp_show(wins[i].h); return; }
    }
}
static void close_selected(void)
{
    int root, pid;
    uint32_t win;
    progs_sel(&root, &pid, &win);
    if (win) { comp_close(win); klog(KLOG_INFO, "tasks: asked a window to close"); sample_soon(); }
}
void sel_changed(void)
{
    int root, pid;
    uint32_t win;
    progs_sel(&root, &pid, &win);
    struct group *g = group_of(root);
    ui_widget_enable(b_show, g && g->nwin && comp_there);
    ui_widget_enable(b_end, g != 0);
    ui_widget_enable(b_kill, g && !g->part);
    /* "End task" for a program with windows, "End" for a process without */
    const char *lb = g && g->nwin && !pid ? "End task" : "End";
    static const char *had;
    if (lb != had) { had = lb; ui_widget_set_text(b_end, lb); }
}
void row_menu(ui_widget *c, int x, int y)
{
    static struct ui_menu_item it[6];
    int sx, sy, root, pid, n = 0;
    uint32_t win;
    progs_sel(&root, &pid, &win);
    struct group *g = group_of(root);
    ui_canvas_scroll(c, &sx, &sy);
    it[n++] = (struct ui_menu_item){ "Show window", C_SHOW, 0, KEY_ENTER, g && g->nwin && comp_there ? 0 : UI_MI_DISABLED, 0, 0 };
    if (win) it[n++] = (struct ui_menu_item){ "Close this window", C_CLOSEWIN, 0, 0, 0, 0, 0 };
    it[n++] = (struct ui_menu_item){ 0, 0, 0, 0, 0, 0, 0 };
    it[n++] = (struct ui_menu_item){ pid ? "End this process" : g && g->nwin ? "End task" : "End", C_END, 0, KEY_DELETE, 0, 0, 0 };
    it[n++] = (struct ui_menu_item){ "End at once", C_KILL, 0, 0, g && !g->part ? 0 : UI_MI_DISABLED, 0, 0 };
    ui_popup_menu(W, list_x + x - sx, list_y + y - sy, it, n);
}

/* ------------------------------------------------------------ the window */
static void layout(void)
{
    int w, h, x = 12, y = 52;
    ui_window_size(W, &w, &h);
    ui_widget_move(tabs, 0, 0, w, 40);
    ui_widget_move(find_l, x, y, 60, 32);
    ui_widget_move(find, x + 62, y, KMIN(320, w - 120), 32);
    list_x = x;
    list_y = y + 42 + 52;
    progs_layout(x, y + 42, w - 2 * x, h - y - 42 - 60);
    ui_widget_move(b_show, x, h - 48, 140, 36);
    ui_widget_move(b_kill, w - x - 290, h - 48, 140, 36);
    ui_widget_move(b_end, w - x - 140, h - 48, 140, 36);
    perf_layout(x, y, w - x, h - y - 8);
    start_layout(x, y, w - 2 * x, h - y - 12);
}
static void go(int p)
{
    page = p;
    int on = p == P_PROGS;
    ui_widget_show(find, on);
    ui_widget_show(find_l, on);
    ui_widget_show(b_show, on);
    ui_widget_show(b_end, on);
    ui_widget_show(b_kill, on);
    progs_show(on);
    perf_show(p == P_PERF);
    start_show(p == P_START ? 1 : p == P_SERV ? 2 : 0);
    if (on) progs_refresh();
    klog(KLOG_INFO, "tasks: page %s", page_nm[p]);
}
static void go_tab(int p)                                /* by keyboard: the page gets the keys */
{
    ui_widget_set_value(tabs, p);
    go(p);
    if (p == P_PROGS) progs_focus();
    else if (p == P_PERF) perf_focus();
    else start_focus();
}

static void applied(void)                                /* a new snapshot is `now` */
{
    static int said;
    comp_ask();                                          /* its answer groups again */
    if (man_scan() && page == P_START) start_refresh();   /* its rows are places in mans[] */
    progs_group();
    perf_push();
    ends_check();
    if (page == P_PROGS) progs_refresh();
    else if (page == P_SERV) start_refresh();
    if (!said && !now->first) { said = 1; klog(KLOG_INFO, "tasks: first numbers"); }
}

static int on_event(const struct ui_event *ev)
{
    char t[64];
    switch (ev->type) {
    case UI_EV_RESIZE: layout(); return 1;
    case UI_EV_PAINT: {
        int w, h;
        ui_window_size(W, &w, &h);
        ui_fill(ev->paint.gc, 0, 0, w, h, ui_color_of(UI_C_WINDOW));
        return 1; }
    case UI_EV_CHANGED:
        if (ev->widget == tabs) go(ev->command.value);
        else if (ev->widget == find) { ui_widget_text(find, t, sizeof t); progs_search(t); }
        return 1;
    case UI_EV_COMMAND: {
        int q = ev->command.id / 16;
        if (q < 0 || q >= (int)KARRAY_SIZE(asked)) return 0;
        switch (ev->command.id % 16) {
        case C_FIND: progs_focus(); return 1;
        case C_SHOW: show_selected(); return 1;
        case C_END: end_ask(0); return 1;
        case C_KILL: end_ask(1); return 1;
        case C_ASK_PART: if (ev->command.value == 1) end_begin(asked[q].root, asked[q].pid, 0); return 1;
        case C_ASK_NOW: if (ev->command.value == 0) end_begin(asked[q].root, asked[q].pid, 1); return 1;
        case C_ASK_KILL: kill_answer(asked[q].root, asked[q].pid, ev->command.value == 0); return 1;
        case C_CLOSEWIN: close_selected(); return 1;
        case C_SV_START: case C_SV_STOP: case C_SV_RESTART: case C_SV_ASK: start_command(ev->command.id, ev->command.value); return 1;
        }
        return 0; }
    case UI_EV_KEY:
        if (!ev->key.down) return 0;
        if (ev->key.mods & MOD_CTRL) {
            if (ev->key.code == KEY_F) { go_tab(P_PROGS); ui_widget_focus(find); ui_textfield_select_all(find); return 1; }
            if (ev->key.code == KEY_TAB) { go_tab((page + (ev->key.mods & MOD_SHIFT ? P_N - 1 : 1)) % P_N); return 1; }
            if (ev->key.code >= KEY_1 && ev->key.code < KEY_1 + P_N) { go_tab(ev->key.code - KEY_1); return 1; }
            return 0;
        }
        if (ev->key.code == KEY_F5) { sample_soon(); return 1; }
        if (ev->key.code == KEY_DOWN && page == P_PROGS) { progs_focus(); return 1; }
        return 0;
    case UI_EV_DESTROY: W = 0; return 1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    if (ui_init(argc, argv, "tasks")) return 1;
    man_scan();
    int icon = ui_app_icon_id("tasks");
    struct ui_window_desc d = { "Task Manager", UI_POS_CENTER, 0, 960, 660, 640, 440, UI_WIN_RESIZABLE,
                                icon ? icon : UI_ICON_PROGRAM, 0, on_event, 0 };
    W = ui_window_open(&d);
    if (!W) return 1;
    tabs = ui_tabs(W, 0, 0, 900, 40, page_nm, P_N, C_TABS);
    find_l = ui_label(W, 12, 52, 60, 32, "Search", UI_VALIGN_MIDDLE);
    find = ui_textfield(W, 74, 52, 320, 32, "", C_FIND);
    progs_build(W);
    b_show = ui_button(W, 12, 552, 140, 36, "Show window", C_SHOW);
    b_kill = ui_button(W, 600, 552, 140, 36, "End at once", C_KILL);
    b_end = ui_button(W, 748, 552, 140, 36, "End task", C_END);
    perf_build(W);
    start_build(W);
    layout();
    go(P_PROGS);
    progs_focus();
    sample_start(applied);
    klog(KLOG_INFO, "tasks: open");
    return ui_run();
}
