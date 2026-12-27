/* wl_tasks.h -- dv_tasks_v1: the open windows for the Task Manager (user/tasks/, docs/task-manager.md), and whether
 * their programs still answer.  Part of wl_server.c, which includes it once (see wl_input.h).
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
