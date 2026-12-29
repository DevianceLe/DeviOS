/* wl_tasks.h -- dv_tasks_v1: the open windows for the Task Manager (user/tasks/, docs/task-manager.md), and whether
 * their programs still answer; "Not responding" (alive_*, below).  Part of wl_server.c, which includes it once (see wl_input.h).
 *
 *   list (0)            -> window (0: handle, pid, app id, title, state) for each window, then done (1)
 *   close (1: handle)   asks the program to close that window, as the window's close button does
 *   show (2: handle)    brings it to the front
 *
 * state: 1 minimised, 2 in front, 4 its program does not answer, 8 stands in for a program that is being restarted.
 * Each list also sends xdg_wm_base.ping to every program that has no ping open; one that has not answered it for 5 s
 * does not answer.  Nobody is pinged while no Task Manager asks.  Offered to /usr/bin/dv-tasks alone (it hands out
 * window titles and can close windows), found out once, when the client connects (client_is, wl_clip.h). */
#define TASKS_SILENT_MS 5000

static void tasks_ping(void)
{
    for (int i = 0; i < WLC_MAX; i++) {
        struct wlc *c = &clients[i];
        if (!c->used || c->dead || c->pinged) continue;
        for (uint32_t id = 1; id < c->nobjs; id++)
            if (c->objs[id] && c->objs[id]->ifc == &I_wmbase) {
                c->pinged = clock_ms();
                post(c, id, 0, "u", next_serial());
                flush(c);
                break;
            }
    }
}

/* notresp: "Not responding", for DeviOS's programs and every other one alike, means only this: the person clicked or typed into
 * one of its windows, or pressed its close button, and the program has not answered xdg_wm_base.ping for ALIVE_MS since.  A
 * program that is starting (no window yet), idle, hidden or minimised is never pinged for it, and one whose windows are all
 * gone by then (it is closing) is not called that.  Time in which we do not read it (held for the GPU, its share of time used up)
 * or do not run at all (a stall, the computer asleep) does not count.  Said once a wait; its pong ends the wait. */
#define ALIVE_MS 10000

static uint32_t wmbase_of(struct wlc *c)
{
    for (uint32_t id = 1; id < c->nobjs; id++) if (c->objs[id] && c->objs[id]->ifc == &I_wmbase) return id;
    return 0;
}

static struct wtop *alive_top(struct wlc *c)              /* one of its windows on the screen, 0 */
{
    for (int i = 0; i < WL_TOPS; i++)
        if (tops[i].used && tops[i].o && tops[i].o->c == c && tops[i].win && !tops[i].orphan) return &tops[i];
    return 0;
}

static void alive_want(struct wlc *c)
{
    if (!c || !c->used || c->dead || c->alive_t) return;
    uint32_t id = wmbase_of(c);
    if (!id || !alive_top(c)) return;
    c->alive_t = clock_ms();
    if (c->pinged) return;                                /* the Task Manager's ping is open: its pong does as well */
    c->pinged = c->alive_t;
    post(c, id, 0, "u", next_serial());
    flush(c);
}

static void alive_pong(struct wlc *c)
{
    if (c->silent) klog(KLOG_INFO, "wl: client %d pid %d answers again", c->idx, c->pid);
    c->pinged = 0;
    c->alive_t = 0;
    c->silent = 0;
}

static void alive_tick(void)
{
    static uint64_t last;
    uint64_t now = clock_ms(), gap = last && now > last ? now - last : 0;
    last = now;
    for (int i = 0; i < WLC_MAX; i++) {
        struct wlc *c = &clients[i];
        if (!c->used || c->dead || !c->alive_t || c->silent) continue;
        if (gap > 2000 || c->held || c->late) { c->alive_t += gap; continue; }   /* not its time */
        if (now - c->alive_t < ALIVE_MS) continue;
        struct wtop *t = alive_top(c);
        if (!t) { c->alive_t = 0; continue; }             /* its windows are gone: nobody waits for it */
        c->silent = 1;
        char name[64], b[160];
        if (c->known[0]) strlcpy(name, c->kname, sizeof name);
        else if (!comp_prog_name(t->win, name, sizeof name)) strlcpy(name, "This program", sizeof name);
        klog(KLOG_INFO, "wl: client %d pid %d does not answer (no pong %d s after a click, key or close)", c->idx, c->pid, ALIVE_MS / 1000);
        ksnprintf(b, sizeof b, "%s is not answering. It may be busy: wait a little, or close it.", name);
        ui_notify("Not responding", b, UI_ICON_WARNING);
    }
}

static void d_tasks(struct wlc *c, struct wlo *o, int op, struct wla *a)
{
    struct ui_window *w;
    if (op) {
        w = wm_win((ui_window *)(uintptr_t)a[0].u);
        if (!w || w->closing) return;
        if (op == 1) wm_request_close(w);
        else ui_window_focus(wm_handle(w));
        return;
    }
    uint64_t now = clock_ms();
    for (int i = 0; (w = wm_win_by_index(i)); i++) {
        struct wtop *t = top_of_win(wm_handle(w));
        struct wlc *p = t && t->o ? t->o->c : 0;
        uint32_t st = (w->minimized ? 1 : 0) | (w == wm_focused() ? 2 : 0) | (w->ghost ? 8 : 0);
        if (w->closing) continue;
        if (p && p->pinged && !p->held && now - p->pinged > TASKS_SILENT_MS) st |= 4;     /* held: we do not read it now */
        post(c, o->id, 0, "uissu", (uint32_t)(uintptr_t)wm_handle(w), p ? p->pid : 0, t ? t->app_id : "", w->title, st);
    }
    post(c, o->id, 1, "");
    tasks_ping();
}
static const char *const r_tasks[] = { "", "u", "u" };
const struct wli I_tasks = { "dv_tasks_v1", N(r_tasks), r_tasks, d_tasks, 0 };
