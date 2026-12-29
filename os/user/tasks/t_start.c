/* t_start.c -- "Starts by itself" (the programs the shell starts after the desktop is up, and what DeviOS starts once at
 * each start) and "Services" (the daemons the kernel keeps running: kernel/addons/linux/svc.c, and the network add-on's).
 *
 * Services: with /proc/svc (linux.ko) a service can be stopped, started and restarted; "restart" there does not count as
 * a failure.  Without it, Restart ends the process and the kernel starts it again: that does count, and three ends in ten
 * minutes make the kernel start the previous version, so the Task Manager allows two in ten minutes (/run/dv-tasks.restarts).
 *
 * The switches are /etc/devios/autostart.conf (docs/settings-list.md): `ID=on` or `ID=off`, the last line
 * of an ID counts, no line: what X-DeviOS-Autostart in its .desktop file says.  A dv-shell that does not read that file
 * yet gets no switches here, only the list. */
#include "tasks.h"

#define CONF "/etc/devios/autostart.conf"
#define JOBS "/usr/share/devios/boot-jobs.d"

static ui_widget *cv, *b_start, *b_stop, *b_restart;
static int page, cw = 600, ch = 300, cur, nrow, knows = -1;   /* knows: this dv-shell reads CONF */
static int ord[MAXM];                                   /* page 1: programs, those that start first */
static char on[MAXM], conf[8192], jobs[16][48], jobexe[16][96];
static int njobs;
#define TOP (page == 1 ? 78 : 64)
#define RH  52

static int shell_knows(void)
{
    static char b[65536 + 16];
    static const char key[] = "autostart.conf";
    size_t keep = 0;
    int fd = dv_open("/usr/bin/dv-shell", DV_O_CLOEXEC, 0), yes = 0;
    long r;
    if (fd < 0) return 0;
    while (!yes && (r = dv_read(fd, b + keep, 65536)) > 0) {
        size_t n = keep + (size_t)r, l = sizeof key - 1;
        for (size_t i = 0; i + l <= n && !yes; i++) yes = b[i] == 'a' && !memcmp(b + i, key, l);
        keep = n < l ? n : l;
        memmove(b, b + n - keep, keep);
    }
    dv_close(fd);
    return yes;
}

static void conf_read(void)
{
    for (int i = 0; i < nmans; i++) on[i] = (char)mans[i].autostart;
    if (rd_file(CONF, conf, sizeof conf) <= 0) { conf[0] = 0; return; }
    for (const char *l = conf; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : 0) {
        const char *e = l, *v;
        while (*e && *e != '\n') e++;
        for (v = l; v < e && *v != '='; v++) { }
        if (*l == '#' || v == e) continue;
        for (int i = 0; i < nmans; i++)
            if (strlen(mans[i].id) == (size_t)(v - l) && !strncmp(mans[i].id, l, (size_t)(v - l))) on[i] = v[1] == 'o' && v[2] == 'n';
    }
}

static int conf_write(const char *id, int want)          /* only this program's line; the rest stays as it is */
{
    static char out[8192 + 128];
    size_t n = 0, il = strlen(id);
    if (rd_file(CONF, conf, sizeof conf) >= (long)sizeof conf - 1) return -EFBIG;       /* longer than we read */
    for (const char *l = conf; *l; ) {
        const char *e = l;
        while (*e && *e != '\n') e++;
        if (strncmp(l, id, il) || l[il] != '=') { memcpy(out + n, l, (size_t)(e - l)); n += (size_t)(e - l); out[n++] = '\n'; }
        l = *e ? e + 1 : e;
    }
    n += (size_t)ksnprintf(out + n, sizeof out - n, "%s=%s\n", id, want ? "on" : "off");
    int fd = dv_open(CONF ".new", 01 | 0100 | 01000 | DV_O_CLOEXEC, 0644);              /* O_WRONLY|O_CREAT|O_TRUNC */
    if (fd < 0) return fd;
    long w = dv_write(fd, out, n);
    dv_close(fd);
    return w != (long)n ? -EIO : (int)dv_rename(CONF ".new", CONF);
}


/* ------------------------------------------------------------ the services */
struct srv { const struct part *pt; char name[24]; int si; };     /* si: its line in now->sv, -1 */
static struct srv srv[MAXS];
static int nsrv;

static void srv_list(void)
{
    nsrv = 0;
    for (int i = 0; i < nparts && nsrv < MAXS; i++) {
        if (parts[i].daemon != SV_KEPT && parts[i].daemon != SV_NET) continue;
        srv[nsrv] = (struct srv){ &parts[i], "", -1 };
        strlcpy(srv[nsrv++].name, parts[i].exe, sizeof srv[0].name);
    }
    for (int k = 0; k < now->nsv; k++) {                 /* /proc/svc: the kernel's own list */
        int i = 0;
        while (i < nsrv && strcmp(srv[i].name, now->sv[k].name)) i++;
        if (i == nsrv && nsrv < MAXS) { srv[nsrv] = (struct srv){ part_by_exe(now->sv[k].name), "", -1 }; strlcpy(srv[nsrv++].name, now->sv[k].name, sizeof srv[0].name); }
        if (i < nsrv) srv[i].si = k;
    }
}
static const struct proc *srv_proc(const struct srv *v)
{
    int pid = v->si >= 0 ? now->sv[v->si].pid : 0;
    for (int j = 0; j < now->n; j++) {
        const struct proc *q = &now->p[j];
        if (pid ? q->pid == pid : q->ring3 && v->pt && part_of(q) == v->pt) return q;
    }
    return 0;
}
static const char *srv_state(const struct srv *v)
{
    if (v->si >= 0) {
        const char *s = now->sv[v->si].state;
        return !strcmp(s, "running") ? "Running" : !strcmp(s, "stopped") ? "Stopped" : !strcmp(s, "off") ? "Off at start"
             : !strcmp(s, "missing") ? "Not installed" : "Starting" DOTS;
    }
    return srv_proc(v) ? "Running" : "Not running";
}
static int kept(const struct srv *v) { return v->si >= 0; }            /* /proc/svc knows it: it can be stopped */

/* the restarts by ending the process: no more than two in ten minutes (the kernel takes a third for a broken program) */
#define RESTARTS "/run/dv-tasks.restarts"
static int restarts_of(const char *name, uint64_t *oldest)
{
    char t[2048];
    int n = 0;
    uint64_t now_ms = clock_ms();
    *oldest = now_ms;
    if (rd_file(RESTARTS, t, sizeof t) <= 0) return 0;
    for (char *l = t; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : 0) {
        size_t k = strlen(name);
        if (strncmp(l, name, k) || l[k] != ' ') continue;
        uint64_t at = kstrtoull(l + k + 1, 0, 10);
        if (at <= now_ms && now_ms - at < 600000) { n++; if (at < *oldest) *oldest = at; }
    }
    return n;
}
static void restart_note(const char *name)
{
    char t[2048], o[2200];
    size_t n = 0;
    uint64_t now_ms = clock_ms();
    if (rd_file(RESTARTS, t, sizeof t) < 0) t[0] = 0;
    for (char *l = t; *l; ) {                            /* the last ten minutes' lines stay */
        char *e = strchr(l, '\n'), *sp = strchr(l, ' ');
        if (!e) break;
        uint64_t at = sp && sp < e ? kstrtoull(sp + 1, 0, 10) : 0;
        if (at <= now_ms && now_ms - at < 600000 && n + (size_t)(e - l) + 2 < sizeof o) { memcpy(o + n, l, (size_t)(e + 1 - l)); n += (size_t)(e + 1 - l); }
        l = e + 1;
    }
    n += (size_t)ksnprintf(o + n, sizeof o - n, "%s %llu\n", name, (unsigned long long)now_ms);
    int fd = dv_open(RESTARTS, 01 | 0100 | 01000 | DV_O_CLOEXEC, 0600);
    if (fd >= 0) { dv_write(fd, o, n); dv_close(fd); }
}
static int svc_write(const char *word, const char *name)
{
    char l[64];
    int fd = dv_open("/proc/svc", 2 | DV_O_CLOEXEC, 0), n = ksnprintf(l, sizeof l, "%s %s\n", word, name);
    if (fd < 0) return fd;
    long w = dv_write(fd, l, (size_t)n);
    dv_close(fd);
    klog(KLOG_INFO, "tasks: service %s: %s (%ld)", name, word, w);
    sample_soon();
    return w == n ? 0 : (int)(w < 0 ? w : -EIO);
}
/* restart a service: pid 0 only asks whether it may.  0, or -1 with why */
int svc_restart(const struct part *pt, int pid, char *why, size_t cap)
{
    uint64_t oldest;
    for (int k = 0; k < now->nsv; k++)
        if (!strcmp(now->sv[k].name, pt->exe)) return pid ? svc_write("restart", pt->exe) : 0;
    int n = restarts_of(pt->exe, &oldest);
    if (n >= 2) {
        int min = (int)((600000 - (clock_ms() - oldest)) / 60000) + 1;
        ksnprintf(why, cap, "%s was restarted twice in the last ten minutes. Once more and DeviOS would take it for a broken program "
                  "and start its previous version. You can restart it again in %d minute%s.", pt->name, min, min > 1 ? "s" : "");
        return -1;
    }
    if (!pid) return 0;
    restart_note(pt->exe);
    dv_kill(pid, 15);
    klog(KLOG_INFO, "tasks: service %s: restart by ending it", pt->exe);
    sample_soon();
    return 0;
}

static int sv_q;                                         /* the question open: which service, what */
static void srv_buttons(void)
{
    const struct srv *v = page == 2 && cur >= 0 && cur < nsrv ? &srv[cur] : 0;
    const struct proc *q = v ? srv_proc(v) : 0;
    int stopped = v && v->si >= 0 && !strcmp(now->sv[v->si].state, "stopped");
    ui_widget_enable(b_start, v && kept(v) && stopped);
    ui_widget_enable(b_stop, v && kept(v) && !stopped && q);
    ui_widget_enable(b_restart, v && q);
}
void start_command(int cmd, int value)
{
    static const char *const ok[1] = { "OK" };
    int k = cmd / 16, c = cmd % 16;
    if (c != C_SV_ASK) k = cur;
    if (k < 0 || k >= nsrv) return;
    struct srv *v = &srv[k];
    const struct proc *q = srv_proc(v);
    char t[600], m[96], why[300];
    const char *nm = v->pt ? v->pt->name : v->name;
    if (c == C_SV_START) { if (svc_write("start", v->name) < 0) ui_message_box(W, "Not started", "DeviOS did not take the request.", UI_ICON_ERROR, ok, 1, 0); return; }
    if (c == C_SV_STOP || c == C_SV_RESTART) {
        static const char *const st[2] = { "Cancel", "Stop it" }, *const rs[2] = { "Cancel", "Restart it" };
        if (c == C_SV_RESTART && v->pt && svc_restart(v->pt, 0, why, sizeof why) < 0) { ui_message_box(W, "Not now", why, UI_ICON_INFO, ok, 1, 0); return; }
        ksnprintf(m, sizeof m, c == C_SV_STOP ? "Stop %s?" : "Restart %s?", nm);
        if (c == C_SV_STOP)
            ksnprintf(t, sizeof t, "It stays stopped until you start it here or DeviOS starts again. %s", v->pt ? v->pt->what : "");
        else ksnprintf(t, sizeof t, "It stops and starts again at once. %s", v->pt ? v->pt->what : "");
        sv_q = c;
        ui_message_box(W, m, t, UI_ICON_WARNING, c == C_SV_STOP ? st : rs, 2, C_SV_ASK + 16 * k);
        return;
    }
    if (c != C_SV_ASK || value != 1) return;             /* the answer: Cancel is first (Enter), yes is the second */
    if (sv_q == C_SV_STOP) svc_write("stop", v->name);
    else if (sv_q == C_SV_RESTART) {
        if (kept(v)) svc_write("restart", v->name);
        else if (q && v->pt && svc_restart(v->pt, q->pid, why, sizeof why) < 0) ui_message_box(W, "Not now", why, UI_ICON_INFO, ok, 1, 0);
    }
}

static int cmp_m(const void *a, const void *b)
{
    int x = *(const int *)a, y = *(const int *)b;
    return on[x] != on[y] ? on[y] - on[x] : strcasecmp(mans[x].name, mans[y].name);
}

static void jobs_read(void)
{
    int err;
    struct vfs_dirent e;
    vfs_file *d = vfs_open(JOBS, O_RDONLY | O_DIRECTORY, 0, &err);
    njobs = 0;
    if (!d) return;
    while (njobs < 16 && vfs_readdir(d, &e) > 0) if (e.name[0] != '.') strlcpy(jobs[njobs++], e.name, sizeof jobs[0]);
    vfs_close(d);
}

static void toggle(int k)
{
    if (page != 1 || k < 0 || k >= nrow || knows <= 0) return;
    int i = ord[k], r = conf_write(mans[i].id, !on[i]);
    if (r < 0) {
        static const char *const ok[1] = { "OK" };
        ui_message_box(W, "Not saved", "The change could not be saved.", UI_ICON_ERROR, ok, 1, 0);
        return;
    }
    on[i] = !on[i];
    klog(KLOG_INFO, "tasks: %s starts by itself: %s", mans[i].id, on[i] ? "on" : "off");
    ui_canvas_invalidate(cv, 0, 0, -1, -1);
}

static void draw_switch(ui_gc *g, int x, int y, int is_on, int live)
{
    ui_color tr = ui_color_of(is_on ? UI_C_ACCENT : UI_C_BORDER);
    if (!live) tr = (tr & 0xFFFFFF) | 0x70000000u;
    ui_fill_round(g, x, y, 44, 24, 12, tr);
    ui_fill_round(g, is_on ? x + 23 : x + 3, y + 3, 18, 18, 9, ui_color_of(UI_C_SURFACE));
}

static int job_running(int i)
{
    for (int j = 0; jobexe[i][0] && j < now->n; j++) if (!strcmp(now->p[j].exe, jobexe[i])) return 1;
    return 0;
}

static void paint(ui_gc *g, int y0, int y1)
{
    const struct font *f = ui_font(UI_FONT_BODY), *bold = ui_font(UI_FONT_BOLD), *sm = ui_font(UI_FONT_SMALL);
    ui_color text = ui_color_of(UI_C_TEXT), dim = ui_color_of(UI_C_TEXT_DIM);
    char b[200], c[32], m[32];
    ui_fill(g, 0, y0, cw, y1 - y0, ui_color_of(UI_C_SURFACE));
    ui_text_box(g, f, (struct ui_rect){ 16, 12, cw - 32, TOP - 14 }, page == 1 ?
                knows > 0 ? "These programs open by themselves after you sign in to the desktop. A change counts from the next start. Settings has the same list."
                          : "These programs open by themselves after the computer starts. This version of DeviOS cannot change the list yet."
                : now->have_svc ? "The parts of DeviOS that run all the time. One that stops by itself is started again by the kernel; one you stop here stays stopped until you start it or DeviOS starts again."
                : "The parts of DeviOS that run all the time. One that stops is started again by itself. This version of DeviOS can restart them, but not keep one stopped.",
                dim, UI_TEXT_WRAP);
    int y = TOP, k = 0;
    for (int i = 0; page == 1 && i < nrow; i++, y += RH, k++) {
        struct man *p = &mans[ord[i]];
        if (y + RH <= y0 || y >= y1) continue;
        if (k == cur) ui_fill_round(g, 6, y + 1, cw - 12, RH - 2, 8, ui_color_of(UI_C_SELECTION));
        ui_icon(g, man_icon(p), 32, 18, y + 10);
        ui_text(g, bold, 62, y + 7, p->name, -1, text);
        ui_text_box(g, sm, (struct ui_rect){ 62, y + 27, cw - 200, 20 }, p->comment, dim, UI_TEXT_ELLIPSIS);
        ui_text_box(g, f, (struct ui_rect){ cw - 128, y, 50, RH }, on[ord[i]] ? "On" : "Off", dim, UI_ALIGN_RIGHT | UI_VALIGN_MIDDLE);
        draw_switch(g, cw - 66, y + 14, on[ord[i]], knows > 0);
    }
    if (page == 1 && njobs) {
        ui_text(g, bold, 16, y + 14, "Started by DeviOS once at each start", -1, ui_color_of(UI_C_LINK));
        ui_text_box(g, sm, (struct ui_rect){ 16, y + 36, cw - 32, 20 }, "They come with their packages: Software > Installed removes one, and so it no longer starts.", dim, UI_TEXT_ELLIPSIS);
        y += 64;
        for (int i = 0; i < njobs; i++, y += 30) {
            int run = job_running(i);
            ui_fill_round(g, 24, y + 9, 10, 10, 5, run ? ui_color_of(UI_C_SUCCESS) : ui_color_of(UI_C_BORDER));
            ui_text(g, f, 48, y + 4, jobs[i], -1, text);
            ui_text_box(g, sm, (struct ui_rect){ 200, y, cw - 360, 28 }, jobexe[i], dim, UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
            ui_text_box(g, f, (struct ui_rect){ cw - 170, y, 150, 28 }, run ? "Running" : "Done", run ? text : dim, UI_ALIGN_RIGHT | UI_VALIGN_MIDDLE);
        }
    }
    for (int i = 0; page == 2 && i < nsrv; i++, y += RH, k++) {
        const struct srv *v = &srv[i];
        const struct proc *q = srv_proc(v);
        const char *st = srv_state(v);
        if (y + RH <= y0 || y >= y1) continue;
        if (k == cur) ui_fill_round(g, 6, y + 1, cw - 12, RH - 2, 8, ui_color_of(UI_C_SELECTION));
        ui_fill_round(g, 24, y + 20, 12, 12, 6, q ? ui_color_of(UI_C_SUCCESS) : !strcmp(st, "Stopped") ? ui_color_of(UI_C_ERROR) : ui_color_of(UI_C_BORDER));
        ui_text(g, bold, 62, y + 7, v->pt ? v->pt->name : v->name, -1, text);
        if (q) {
            fmt_pm(c, sizeof c, q->cpu_pm);
            fmt_kb(m, sizeof m, q->mem);
            ksnprintf(b, sizeof b, "%s, process %d: %s of the processor, %s of memory%s", v->name, q->pid, c, m,
                      v->si >= 0 && now->sv[v->si].starts > 1 ? ", started again since the computer started" : "");
        } else ksnprintf(b, sizeof b, "%s%s", v->name, v->pt && v->pt->daemon == SV_NET ? ", kept running by the network" : "");
        ui_text_box(g, sm, (struct ui_rect){ 62, y + 27, cw - 240, 20 }, b, dim, UI_TEXT_ELLIPSIS);
        ui_text_box(g, f, (struct ui_rect){ cw - 170, y, 150, RH }, st, q ? text : dim, UI_ALIGN_RIGHT | UI_VALIGN_MIDDLE);
    }
}

void start_refresh(void)
{
    if (!page) return;
    man_scan();
    jobs_read();
    if (page == 1) {
        if (knows < 0) knows = shell_knows();
        conf_read();
        nrow = 0;
        for (int i = 0; i < nmans; i++) if (!mans[i].nodisplay) ord[nrow++] = i;
        kqsort(ord, (size_t)nrow, sizeof ord[0], cmp_m);
        ui_canvas_set_extent(cv, 0, TOP + nrow * RH + (njobs ? 72 + njobs * 30 : 8));
    } else {
        srv_list();
        nrow = nsrv;
        ui_canvas_set_extent(cv, 0, TOP + nrow * RH + 8);
    }
    if (cur >= nrow) cur = nrow - 1;
    if (cur < 0) cur = 0;
    srv_buttons();
    ui_canvas_invalidate(cv, 0, 0, -1, -1);
}

static int cv_event(const struct ui_event *ev)
{
    int vw, vh, sx, sy, k;
    switch (ev->type) {
    case UI_EV_PAINT: paint(ev->paint.gc, ev->paint.y, ev->paint.y + ev->paint.h); return 1;
    case UI_EV_MOUSE_DOWN:
        k = ev->mouse.y >= TOP ? (ev->mouse.y - TOP) / RH : -1;
        if (k < 0 || k >= nrow) return 1;
        cur = k;
        srv_buttons();
        ui_canvas_invalidate(cv, 0, 0, -1, -1);
        if (page == 1 && ev->mouse.x >= cw - 74 && ev->mouse.button == INPUT_BTN_LEFT) toggle(k);
        return 1;
    case UI_EV_KEY:
        if (!ev->key.down || (ev->key.mods & (MOD_CTRL | MOD_ALT))) return 0;
        if (page == 1 && (ev->key.code == KEY_SPACE || ev->key.code == KEY_ENTER)) { toggle(cur); return 1; }
        if (ev->key.code != KEY_DOWN && ev->key.code != KEY_UP) return 0;
        k = cur + (ev->key.code == KEY_DOWN ? 1 : -1);
        if (k >= 0 && k < nrow) cur = k;
        srv_buttons();
        ui_canvas_size(cv, &vw, &vh);
        ui_canvas_scroll(cv, &sx, &sy);
        if (TOP + cur * RH < sy || !cur) ui_canvas_scroll_to(cv, 0, cur ? TOP + cur * RH : 0);
        else if (TOP + (cur + 1) * RH > sy + vh || cur == nrow - 1) ui_canvas_scroll_to(cv, 0, cur == nrow - 1 ? 1 << 20 : TOP + (cur + 1) * RH - vh);
        ui_canvas_invalidate(cv, 0, 0, -1, -1);
        return 1;
    }
    return 0;
}

static int lx, ly, lw, lh;
static void place(void)
{
    int bh = page == 2 ? 52 : 0;
    ui_widget_move(cv, lx, ly, lw, lh - bh);
    ui_widget_move(b_restart, lx + lw - 140, ly + lh - 40, 140, 36);
    ui_widget_move(b_stop, lx + lw - 290, ly + lh - 40, 140, 36);
    ui_widget_move(b_start, lx + lw - 440, ly + lh - 40, 140, 36);
}
void start_show(int p)
{
    if (p && p != page) { cur = 0; ui_canvas_scroll_to(cv, 0, 0); }
    page = p;
    ui_widget_show(cv, p != 0);
    ui_widget_show(b_start, p == 2);
    ui_widget_show(b_stop, p == 2);
    ui_widget_show(b_restart, p == 2);
    place();
    start_refresh();
}
void start_focus(void) { ui_widget_focus(cv); }
void start_layout(int x, int y, int w, int h) { lx = x; ly = y; lw = w; lh = h; cw = w - 12; ch = h; place(); }
void start_build(ui_window *w)
{
    cv = ui_canvas(w, 0, 0, 600, 300, UI_CANVAS_VSCROLL | UI_CANVAS_FOCUSABLE, cv_event, 0);
    b_start = ui_button(w, 0, 0, 140, 36, "Start", C_SV_START);
    b_stop = ui_button(w, 0, 0, 140, 36, "Stop", C_SV_STOP);
    b_restart = ui_button(w, 0, 0, 140, 36, "Restart", C_SV_RESTART);
}
