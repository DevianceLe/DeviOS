/* t_progs.c -- the Programs page.  A program's processes stand together: a process belongs to its parent's program
 * unless the session manager started it as a program of its own, it is a part of the system, a terminal started it, or
 * it has windows of another program than its parent's (a game started by its launcher).  An open program shows its
 * processes and its windows. */
#include "tasks.h"

/* the parts of DeviOS that run as programs.  refuse: never ended from here; the others end only after their warning */
const struct part parts[] = {
    { "dv-compositor", "Windows and screen", "It draws every window on the screen. Ending it closes the windows of programs from outside DeviOS, "
      "such as Firefox, and what is not saved in them is lost. DeviOS starts it again by itself.", 0, SV_NO, 0 },
    { "dv-shell", "Taskbar and Start menu", "The taskbar, the Start menu and the desktop go away for a moment and come back by themselves.", 0, SV_NO, 0 },
    { "dv-session", "Program manager", "It opens programs and brings them back after a crash or an update. Until it is back, no program can be "
      "opened. The kernel starts it again after a moment; your windows stay.", 0, SV_KEPT, 0 },
    { "dv-sound", "Sound", "Sound stops for a moment. It starts again by itself; programs that play now may stay silent until they are opened again.", 0, SV_KEPT, 0 },
    { "dv-power", "Power and fans", "Power plans, fans and dimming wait for a moment. It starts again by itself.", 0, SV_KEPT, 0 },
    { "dv-netd", "Network", "The network stops for a moment. It starts again by itself.", 0, SV_NET, 0 },
    { "dv-wifi", "Wi-Fi", "Wi-Fi is cut off for a moment. It starts again by itself.", 0, SV_NET, 0 },
    { "/usr/bin/dv-builder", "DeviBuilder's keeper", "It looks after DeviBuilder and the programs built with it. Ending it stops what DeviBuilder "
      "is doing and closes it, until DeviOS starts again.", 0, SV_JOB, 1 },
    { "dv-software", "Software updates", "It installs updates. Ending it in the middle of one could leave DeviOS half updated.", 1, SV_NO, 1 },
    { "dv-install", "Installer", "It writes DeviOS to the drive. Ending it could leave a drive that does not start.", 1, SV_NO, 1 },
    { "dv-recovery", "Recovery", "It repairs DeviOS. Ending it half way could leave it broken.", 1, SV_NO, 1 },
};
const int nparts = KARRAY_SIZE(parts);

struct group grp[MAXP];
int ngrp, gof[MAXP];

static const char *base(const char *p) { const char *s = strrchr(p, '/'); return s ? s + 1 : p; }
static const char *exe_of(const struct proc *p) { return base(p->exe[0] ? p->exe : p->name); }

const struct part *part_by_exe(const char *exe)
{
    for (int i = 0; i < nparts; i++) if (!strcmp(exe, parts[i].exe) || !strcmp(base(exe), base(parts[i].exe))) return &parts[i];
    return 0;
}
const struct part *part_of(const struct proc *p)
{
    static const struct part core = { "", "", "It is a part of the system's core and ends when its work is done.", 1, SV_NO, 0 };
    if (!p->ring3) return &core;
    for (int i = 0; i < nparts; i++) {
        if (parts[i].exe[0] == '/' ? strcmp(p->exe, parts[i].exe) : strcmp(exe_of(p), parts[i].exe)) continue;
        if (!strcmp(parts[i].exe, "dv-software") && !strstr(p->cmd, "--daemon")) return 0;      /* the Software window */
        return &parts[i];
    }
    return 0;
}

static int is_shell(const struct proc *p)
{
    static const char *const sh[] = { "dvsh", "sh", "bash", "ash", "busybox", "zsh" };
    for (unsigned i = 0; i < KARRAY_SIZE(sh); i++) if (!strcmp(exe_of(p), sh[i]) || !strcmp(p->name, sh[i])) return 1;
    return 0;
}
static int is_term(const struct proc *p) { return is_shell(p) || !strcmp(exe_of(p), "dv-term"); }
static struct win *win_of(int pid)
{
    for (int i = 0; i < nwins; i++) if (wins[i].pid == pid) return &wins[i];
    return 0;
}

static int root_of(int i, int depth)          /* the index of the process its program is named after */
{
    struct proc *p = &now->p[i];
    int q = -1;
    if (p->inst >= 0 || depth > 24 || p->pid == 1 || part_of(p)) return i;
    for (int k = 0; k < now->n; k++) if (now->p[k].pid == p->ppid) q = k;
    if (q < 0 || now->p[q].pid == 1) return i;
    const struct part *pp = part_of(&now->p[q]);
    if (pp) return pp->kids ? root_of(q, depth + 1) : i;
    int r = root_of(q, depth + 1);
    if (is_term(&now->p[r])) return is_shell(p) ? r : i;
    struct win *a = win_of(p->pid), *b = win_of(now->p[r].pid);
    return a && b && a->app[0] && strcasecmp(a->app, b->app) ? i : r;
}

struct group *group_of(int root)
{
    for (int i = 0; root && i < ngrp; i++) if (grp[i].root == root) return &grp[i];
    return 0;
}

static void name_it(struct group *g, struct proc *p)
{
    struct man *m = g->inst >= 0 ? man_id(now->inst[g->inst].id) : 0;
    struct win *w = 0;
    for (int i = 0; i < now->n && !w; i++) if (gof[i] == (int)(g - grp)) w = win_of(now->p[i].pid);
    if (!m && w) m = man_id(w->app);
    if (!m) m = man_exec(p->exe);
    if (!m && !strcmp(exe_of(p), "dv-software")) m = man_id("update");
    g->icon = UI_ICON_PROGRAM;
    if (g->part && g->part->name[0]) { strlcpy(g->name, g->part->name, sizeof g->name); g->icon = UI_ICON_SETTINGS; return; }
    if (m) { strlcpy(g->name, m->name, sizeof g->name); g->icon = man_icon(m); if (m->nodisplay) g->kind = K_BACK; return; }
    if (w && w->app[0] && ui_app_icon_id(w->app)) g->icon = ui_app_icon_id(w->app);
    if (is_shell(p)) { strlcpy(g->name, "Command line", sizeof g->name); g->icon = UI_ICON_TERMINAL; return; }
    strlcpy(g->name, p->pid == 1 ? "System core" : base(p->name), sizeof g->name);
}

void progs_group(void)
{
    ngrp = 0;
    for (int i = 0; i < now->n; i++) {
        int r = root_of(i, 0);
        struct proc *p = &now->p[i], *q = &now->p[r];
        struct group *g = group_of(q->pid);
        if (!g) {
            g = &grp[ngrp++];
            memset(g, 0, sizeof *g);
            g->root = q->pid;
            g->start = q->start;
            g->inst = q->inst;
            g->part = part_of(q);
            g->kind = K_BACK;
        }
        gof[i] = (int)(g - grp);
        g->nproc++;
        g->threads += p->threads;
        g->cpu_pm += p->cpu_pm;
        g->mem += p->mem;
        g->stopped |= p->state == 'T';
        for (int k = 0; k < nwins; k++) {
            if (wins[k].pid != p->pid) continue;
            g->nwin++;
            g->silent |= (wins[k].st & WS_SILENT) != 0;
            g->ghost |= (wins[k].st & WS_GHOST) != 0;
        }
    }
    for (int i = 0; i < ngrp && !comp_there; i++)
        for (int k = 0; grp[i].inst >= 0 && k < now->nswin; k++)
            if (!strcmp(now->swin[k].app, now->inst[grp[i].inst].id)) { grp[i].nwin++; grp[i].ghost |= now->swin[k].ghost != 0; }
    for (int i = 0; i < ngrp; i++) {
        struct group *g = &grp[i];
        struct proc *p = 0;
        for (int k = 0; k < now->n && !p; k++) if (now->p[k].pid == g->root) p = &now->p[k];
        if (g->nwin || g->inst >= 0) g->kind = K_APP;
        name_it(g, p);
        if (g->part) g->kind = K_SYS;
    }
}

/* ------------------------------------------------------------ the list */
enum { S_NAME, S_CPU, S_MEM, S_THR, S_N };
enum { R_HEAD, R_GROUP, R_PROC, R_WIN };
struct row { int type, i, y, h; };          /* i: the kind, the group, the process or the window */
static struct row rows[MAXP * 2 + MAXW + K_N];
static int nrows, sort = S_CPU, sel, sel_pid, open_g[MAXP], nopen, hot = -1;
static uint32_t sel_win;
static ui_widget *cv, *hd;
static int cw = 600, colx[S_N + 1];
static char filter[64];
static const char *const kind_nm[K_N] = { "Programs", "In the background", "Parts of DeviOS" };
#define HEAD_H 52

static int is_open(int root) { for (int i = 0; i < nopen; i++) if (open_g[i] == root) return 1; return 0; }
static void set_open(int root, int on)
{
    int k = 0;
    for (int i = 0; i < nopen; i++) if (open_g[i] != root && group_of(open_g[i])) open_g[k++] = open_g[i];
    nopen = k;
    if (on && nopen < MAXP) open_g[nopen++] = root;
}
static int can_open(const struct group *g) { return g->nproc > 1 || (comp_there && g->nwin); }

int win_group(const struct win *w)
{
    for (int k = 0; w->pid && k < now->n; k++) if (now->p[k].pid == w->pid) return gof[k];
    return -1;
}

static uint64_t key_of(int cpu, uint32_t mem, int thr)
{
    return sort == S_CPU ? (uint64_t)((cpu + 5) / 10) : sort == S_MEM ? mem >> 10 : (uint64_t)thr;
}
static int cmp_g(const void *a, const void *b)
{
    const struct group *x = &grp[*(const int *)a], *y = &grp[*(const int *)b];
    if (sort != S_NAME) {
        uint64_t p = key_of(x->cpu_pm, x->mem, x->threads), q = key_of(y->cpu_pm, y->mem, y->threads);
        if (p != q) return p < q ? 1 : -1;
    }
    int c = strcasecmp(x->name, y->name);
    return c ? c : x->root - y->root;
}
static int cmp_p(const void *a, const void *b)
{
    const struct proc *x = &now->p[*(const int *)a], *y = &now->p[*(const int *)b];
    if (sort != S_NAME) {
        uint64_t p = key_of(x->cpu_pm, x->mem, x->threads), q = key_of(y->cpu_pm, y->mem, y->threads);
        if (p != q) return p < q ? 1 : -1;
    }
    return x->pid - y->pid;
}

static int has(const char *hay, const char *t)            /* case does not count */
{
    size_t n = strlen(t);
    for (; *hay; hay++) if (!strncasecmp(hay, t, n)) return 1;
    return !n;
}
static int matches(int gi)
{
    if (!filter[0] || has(grp[gi].name, filter)) return 1;
    for (int i = 0; i < now->n; i++)
        if (gof[i] == gi && (has(now->p[i].name, filter) || has(now->p[i].role, filter) || has(now->p[i].exe, filter))) return 1;
    for (int i = 0; i < nwins; i++) if (has(wins[i].title, filter) && win_group(&wins[i]) == gi) return 1;
    return 0;
}

static void add_row(int type, int i, int *y)
{
    int h = type == R_HEAD ? 34 : type == R_GROUP ? 38 : 28;
    rows[nrows++] = (struct row){ type, i, *y, h };
    *y += h;
}

void progs_refresh(void)
{
    static int ord[MAXP], pr[MAXP];
    static char said[128];
    int y = 0;
    nrows = 0;
    for (int k = 0; k < K_N; k++) {
        int n = 0;
        for (int i = 0; i < ngrp; i++) if (grp[i].kind == k && matches(i)) ord[n++] = i;
        if (!n) continue;
        kqsort(ord, (size_t)n, sizeof ord[0], cmp_g);
        add_row(R_HEAD, k, &y);
        for (int i = 0; i < n; i++) {
            add_row(R_GROUP, ord[i], &y);
            if (!is_open(grp[ord[i]].root) || !can_open(&grp[ord[i]])) continue;
            for (int j = 0; comp_there && j < nwins; j++) if (win_group(&wins[j]) == ord[i]) add_row(R_WIN, j, &y);
            if (grp[ord[i]].nproc < 2) continue;
            int m = 0;
            for (int j = 0; j < now->n; j++) if (gof[j] == ord[i]) pr[m++] = j;
            kqsort(pr, (size_t)m, sizeof pr[0], cmp_p);
            for (int j = 0; j < m; j++) add_row(R_PROC, pr[j], &y);
        }
    }
    if (sel && !group_of(sel)) sel = sel_pid = 0, sel_win = 0;
    if (sel_pid) {
        int there = 0;
        for (int j = 0; j < now->n; j++) there |= now->p[j].pid == sel_pid;
        if (!there) sel_pid = 0;
    }
    if (sel_win) {
        int there = 0;
        for (int j = 0; j < nwins; j++) there |= wins[j].h == sel_win;
        if (!there) sel_win = 0;
    }
    ui_canvas_set_extent(cv, 0, y + 8);
    ui_canvas_invalidate(cv, 0, 0, -1, -1);
    ui_canvas_invalidate(hd, 0, 0, -1, -1);
    sel_changed();
    char m[128];                                          /* tests find the rows through the log: a line when a program comes or goes */
    ksnprintf(m, sizeof m, "tasks: %d processes in %d programs, %d windows%s", now->n, ngrp, nwins, comp_there ? "" : " (not told)");
    if (strcmp(m, said)) { strlcpy(said, m, sizeof said); klog(KLOG_DEBUG, "%s", m); }
}

static void cell(ui_gc *g, const struct font *f, int c, int y, int h, const char *t, int heat, ui_color ink)
{
    int x = colx[c], w = colx[c + 1] - colx[c];
    if (heat > 0) ui_fill(g, x + 1, y, w - 1, h, (ui_color_of(UI_C_ACCENT) & 0xFFFFFF) | (uint32_t)(24 + KCLAMP(heat, 0, 100) * 110 / 100) << 24);
    ui_text_box(g, f, (struct ui_rect){ x, y, w - 12, h }, t, ink, UI_ALIGN_RIGHT | UI_VALIGN_MIDDLE);
}
static void cells(ui_gc *g, int y, int h, int pm, uint32_t mem, int thr, int heat)
{
    const struct font *f = ui_font(UI_FONT_BODY);
    ui_color t = ui_color_of(UI_C_TEXT), d = ui_color_of(UI_C_TEXT_DIM);
    char b[32];
    fmt_pm(b, sizeof b, pm);
    cell(g, f, S_CPU, y, h, b, heat ? (pm + 5) / 10 : 0, pm >= 1 ? t : d);
    fmt_kb(b, sizeof b, mem);
    cell(g, f, S_MEM, y, h, b, heat && now->mem_total ? (int)((uint64_t)mem * 100 / now->mem_total) : 0, t);
    ksnprintf(b, sizeof b, "%d", thr);
    cell(g, f, S_THR, y, h, b, 0, thr > 1 ? t : d);
}

static void chevron(ui_gc *g, int x, int y, int down, ui_color c)
{
    for (int d = 0; d < 2; d++) {
        if (down) { ui_line(g, x, y + 3 + d, x + 4, y + 7 + d, c); ui_line(g, x + 4, y + 7 + d, x + 8, y + 3 + d, c); }
        else { ui_line(g, x + 2 + d, y + 1, x + 6 + d, y + 5, c); ui_line(g, x + 6 + d, y + 5, x + 2 + d, y + 9, c); }
    }
}
static void win_mark(ui_gc *g, int x, int y, ui_color c)  /* a small window: the rows of an open program's windows */
{
    ui_fill_round(g, x, y, 16, 12, 2, (c & 0xFFFFFF) | 0x60000000u);
    ui_fill(g, x + 1, y + 3, 14, 8, ui_color_of(UI_C_SURFACE));
}

static void paint(ui_gc *g, int y0, int y1)
{
    const struct font *f = ui_font(UI_FONT_BODY), *bold = ui_font(UI_FONT_BOLD), *sm = ui_font(UI_FONT_SMALL);
    ui_color text = ui_color_of(UI_C_TEXT), dim = ui_color_of(UI_C_TEXT_DIM);
    char b[160];
    ui_fill(g, 0, y0, cw, y1 - y0, ui_color_of(UI_C_SURFACE));
    if (!nrows) {
        ui_text_box(g, f, (struct ui_rect){ 0, 40, cw, 30 }, now->first ? "Looking" DOTS : "Nothing here has that name.", dim, UI_ALIGN_CENTER);
        return;
    }
    for (int k = 0; k < nrows; k++) {
        struct row *r = &rows[k];
        if (r->y + r->h <= y0 || r->y >= y1) continue;
        int right = colx[S_CPU] - 8;
        if (r->type == R_HEAD) {
            int n = 0;
            for (int i = k + 1; i < nrows && rows[i].type != R_HEAD; i++) n += rows[i].type == R_GROUP;
            ksnprintf(b, sizeof b, "%s (%d)", kind_nm[r->i], n);
            ui_text_box(g, bold, (struct ui_rect){ 14, r->y, cw - 28, r->h }, b, ui_color_of(UI_C_LINK), UI_VALIGN_MIDDLE);
            continue;
        }
        if (r->type == R_WIN) {
            const struct win *w = &wins[r->i];
            int on = sel_win == w->h;
            if (on) ui_fill_round(g, 4, r->y + 1, cw - 8, r->h - 2, 6, ui_color_of(UI_C_SELECTION));
            else if (k == hot) ui_fill_round(g, 4, r->y + 1, cw - 8, r->h - 2, 6, (text & 0xFFFFFF) | 0x12000000u);
            win_mark(g, 72, r->y + 8, text);
            int x = 98;
            ui_text_box(g, f, (struct ui_rect){ x, r->y, right - x - 120, r->h }, w->title[0] ? w->title : "Window without a title", text,
                        UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
            const char *st = (w->st & WS_SILENT) ? "not answering" : (w->st & WS_GHOST) ? "coming back" : (w->st & WS_MIN) ? "minimized"
                           : (w->st & WS_FRONT) ? "in front" : "";
            ui_text_box(g, sm, (struct ui_rect){ right - 120, r->y, 120, r->h }, st, (w->st & WS_SILENT) ? ui_color_of(UI_C_ERROR) : dim,
                        UI_ALIGN_RIGHT | UI_VALIGN_MIDDLE);
            continue;
        }
        struct group *gr = r->type == R_GROUP ? &grp[r->i] : &grp[gof[r->i]];
        int on = r->type == R_GROUP ? sel == gr->root && !sel_pid && !sel_win : sel_pid && sel_pid == now->p[r->i].pid;
        if (on) ui_fill_round(g, 4, r->y + 1, cw - 8, r->h - 2, 6, ui_color_of(UI_C_SELECTION));
        else if (k == hot) ui_fill_round(g, 4, r->y + 1, cw - 8, r->h - 2, 6, (text & 0xFFFFFF) | 0x12000000u);
        if (r->type == R_GROUP) cells(g, r->y, r->h, gr->cpu_pm, gr->mem, gr->threads, !on);
        else cells(g, r->y, r->h, now->p[r->i].cpu_pm, now->p[r->i].mem, now->p[r->i].threads, 0);
        if (r->type == R_PROC) {
            struct proc *p = &now->p[r->i];
            ksnprintf(b, sizeof b, "%s", p->role[0] ? p->role : base(p->name));
            int x = ui_text(g, f, 72, r->y + (r->h - ui_font_height(f)) / 2, b, -1, text);
            ksnprintf(b, sizeof b, "process %d", p->pid);
            ui_text_box(g, sm, (struct ui_rect){ x + 12, r->y, right - x - 12, r->h }, b, dim, UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
            continue;
        }
        if (can_open(gr)) chevron(g, 16, r->y + r->h / 2 - 5, is_open(gr->root), dim);
        ui_icon(g, gr->icon, 24, 34, r->y + 7);
        const char *st = end_state(gr->root);
        int bad = !st && gr->silent;
        if (!st) st = gr->silent ? "Not answering" : gr->ghost ? "Restarting" DOTS : gr->stopped ? "Paused" : 0;
        int sw = st ? ui_text_width(bold, st, -1) + 20 : 0;
        strlcpy(b, gr->name, sizeof b);
        int nw = ui_text_width(f, b, -1);
        char more[48] = "";
        if (gr->nwin && gr->nproc > 1) ksnprintf(more, sizeof more, "%d window%s, %d processes", gr->nwin, gr->nwin > 1 ? "s" : "", gr->nproc);
        else if (gr->nwin) ksnprintf(more, sizeof more, "%d window%s", gr->nwin, gr->nwin > 1 ? "s" : "");
        else if (gr->nproc > 1) ksnprintf(more, sizeof more, "%d processes", gr->nproc);
        if (nw > right - 72 - sw) nw = right - 72 - sw;
        if (nw < 0) nw = 0;
        ui_text_box(g, f, (struct ui_rect){ 72, r->y, nw + 2, r->h }, b, text, UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
        int x = 72 + nw;
        if (st) {
            ui_fill_round(g, x + 10, r->y + 8, sw - 4, r->h - 16, 8, bad ? ui_color_of(UI_C_ERROR) : ui_color_of(UI_C_RAISED));
            ui_text_box(g, bold, (struct ui_rect){ x + 10, r->y + 8, sw - 4, r->h - 16 }, st, bad ? UI_HEX(0x2A0610) : text, UI_ALIGN_CENTER | UI_VALIGN_MIDDLE);
            x += sw + 6;
        }
        if (more[0] && right - x - 14 > 40)
            ui_text_box(g, sm, (struct ui_rect){ x + 14, r->y, right - x - 14, r->h }, more, dim, UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
    }
}

static int hd_event(const struct ui_event *ev)
{
    static const char *const nm[S_N] = { "Name", "Processor", "Memory", "Threads" };
    if (ev->type == UI_EV_MOUSE_DOWN) {
        for (int c = 0; c < S_N; c++) if (ev->mouse.x >= colx[c] && ev->mouse.x < colx[c + 1]) sort = c;
        klog(KLOG_INFO, "tasks: sorted by %s", nm[sort]);
        progs_refresh();
        return 1;
    }
    if (ev->type != UI_EV_PAINT) return 0;
    ui_gc *g = ev->paint.gc;
    const struct font *f = ui_font(UI_FONT_BODY), *bold = ui_font(UI_FONT_BOLD);
    char b[48];
    ui_fill(g, 0, 0, cw + 12, HEAD_H, ui_color_of(UI_C_RAISED));
    for (int c = 0; c < S_N; c++) {
        int x = colx[c], w = colx[c + 1] - x;
        ui_color ink = ui_color_of(c == sort ? UI_C_TEXT : UI_C_TEXT_DIM);
        if (c == sort) ui_fill(g, x, HEAD_H - 3, w, 3, ui_color_of(UI_C_ACCENT));
        b[0] = 0;
        if (c == S_CPU) fmt_pm(b, sizeof b, now->cpu_pm);
        else if (c == S_MEM && now->mem_total) ksnprintf(b, sizeof b, "%d %%", (int)((now->mem_total - now->mem_free) * 100 / now->mem_total));
        else if (c == S_THR) { int t = 0; for (int i = 0; i < now->n; i++) t += now->p[i].threads; ksnprintf(b, sizeof b, "%d", t); }
        if (c) ui_text_box(g, bold, (struct ui_rect){ x, 5, w - 12, 20 }, b, ui_color_of(UI_C_TEXT), UI_ALIGN_RIGHT | UI_VALIGN_MIDDLE);
        ui_text_box(g, f, (struct ui_rect){ c ? x : 14, c ? 26 : 5, c ? w - 12 : w - 14, c ? 20 : HEAD_H - 8 }, nm[c], ink,
                    (c ? UI_ALIGN_RIGHT : UI_ALIGN_LEFT) | UI_VALIGN_MIDDLE);
    }
    return 1;
}

static int row_at(int y)
{
    for (int k = 0; k < nrows; k++) if (y >= rows[k].y && y < rows[k].y + rows[k].h) return rows[k].type == R_HEAD ? -1 : k;
    return -1;
}
static int group_of_row(const struct row *r)
{
    return r->type == R_GROUP ? r->i : r->type == R_PROC ? gof[r->i] : win_group(&wins[r->i]);
}
static void choose(int k)
{
    struct row *r = &rows[k];
    int vw, vh, sx, sy, gi = group_of_row(r);
    if (gi < 0) return;
    sel = grp[gi].root;
    sel_pid = r->type == R_PROC ? now->p[r->i].pid : 0;
    sel_win = r->type == R_WIN ? wins[r->i].h : 0;
    ui_canvas_size(cv, &vw, &vh);
    ui_canvas_scroll(cv, &sx, &sy);
    if (r->y < sy) ui_canvas_scroll_to(cv, 0, r->y < 40 ? 0 : r->y);
    else if (r->y + r->h > sy + vh) ui_canvas_scroll_to(cv, 0, r->y + r->h - vh);
    ui_canvas_invalidate(cv, 0, 0, -1, -1);
    sel_changed();
}
static int sel_row(void)
{
    for (int k = 0; k < nrows; k++) {
        if (rows[k].type == R_WIN && sel_win && wins[rows[k].i].h == sel_win) return k;
        if (rows[k].type == R_PROC && sel_pid && now->p[rows[k].i].pid == sel_pid) return k;
        if (rows[k].type == R_GROUP && !sel_pid && !sel_win && sel && grp[rows[k].i].root == sel) return k;
    }
    return -1;
}

static int cv_event(const struct ui_event *ev)
{
    int k;
    switch (ev->type) {
    case UI_EV_PAINT:
        paint(ev->paint.gc, ev->paint.y, ev->paint.y + ev->paint.h);
        return 1;
    case UI_EV_MOUSE_MOVE:
    case UI_EV_MOUSE_LEAVE:
        k = ev->type == UI_EV_MOUSE_LEAVE ? -1 : row_at(ev->mouse.y);
        if (k != hot) { hot = k; ui_canvas_invalidate(cv, 0, 0, -1, -1); }
        return 1;
    case UI_EV_MOUSE_DOWN:
        k = row_at(ev->mouse.y);
        if (k < 0) return 1;
        choose(k);
        if (ev->mouse.button == INPUT_BTN_RIGHT) { row_menu(cv, ev->mouse.x, ev->mouse.y); return 1; }
        if (rows[k].type == R_WIN && ev->mouse.clicks == 2) { show_selected(); return 1; }
        if (rows[k].type == R_GROUP && can_open(&grp[rows[k].i]) && (ev->mouse.x < 32 || ev->mouse.clicks == 2)) {
            set_open(sel, !is_open(sel));
            progs_refresh();
        }
        return 1;
    case UI_EV_KEY:
        if (!ev->key.down || (ev->key.mods & (MOD_CTRL | MOD_ALT))) return 0;
        k = sel_row();
        switch (ev->key.code) {
        case KEY_DOWN: case KEY_UP: {
            int d = ev->key.code == KEY_DOWN ? 1 : -1;
            for (k = k < 0 ? (d > 0 ? 0 : nrows) : k + d; k >= 0 && k < nrows; k += d) if (rows[k].type != R_HEAD) { choose(k); break; }
            return 1; }
        case KEY_RIGHT: case KEY_LEFT:
            if (!sel) return 1;
            if (ev->key.code == KEY_LEFT) sel_pid = 0, sel_win = 0;
            set_open(sel, ev->key.code == KEY_RIGHT);
            progs_refresh();
            return 1;
        case KEY_DELETE: end_selected(); return 1;
        case KEY_ENTER: case KEY_KPENTER: show_selected(); return 1;
        }
        return 0;
    }
    return 0;
}

void progs_sel(int *root, int *pid, uint32_t *win) { *root = sel; *pid = sel_pid; *win = sel_win; }
void progs_search(const char *t) { strlcpy(filter, t, sizeof filter); ui_canvas_scroll_to(cv, 0, 0); progs_refresh(); }
void progs_focus(void) { ui_widget_focus(cv); }
void progs_show(int on) { ui_widget_show(cv, on); ui_widget_show(hd, on); }
void progs_layout(int x, int y, int w, int h)
{
    static const int cwid[S_N] = { 0, 104, 104, 88 };
    cw = w - 12;
    colx[S_N] = cw;
    for (int c = S_N - 1; c > 0; c--) colx[c] = colx[c + 1] - cwid[c];
    colx[0] = 0;
    ui_widget_move(hd, x, y, w, HEAD_H);
    ui_widget_move(cv, x, y + HEAD_H, w, h - HEAD_H);
}
void progs_build(ui_window *w)
{
    hd = ui_canvas(w, 0, 0, 600, HEAD_H, 0, hd_event, 0);
    cv = ui_canvas(w, 0, HEAD_H, 600, 300, UI_CANVAS_VSCROLL | UI_CANVAS_FOCUSABLE, cv_event, 0);
}
