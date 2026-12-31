/* wl_clip.h -- the clipboard between Wayland clients
 * (wl_data_device's selection; its drags are wl_dnd.h's).
 *
 * Part of wl_server.c, which includes it once (see wl_input.h).  The server
 * keeps no data: a paste hands the reader's pipe to the program that copied,
 * so what was copied goes away with that program.  An offer names its source
 * by uid; reading one whose source is gone gives an empty pipe.
 * DeviOS's own programs use it too (user/libdvui/ui_clip.c).
 *
 * ext_data_control_manager_v1, the same clipboard for a program that has no window here and so never the
 * focus.  It reads the clipboard at any time, so it is offered to one program alone, by the file the client runs
 * (/proc/PID/exe), looked at once, when it connects: since screen-clip dv-rcclip, which shares the clipboard
 * with the PC's screen viewer while one watches (user/rcclip/rcclip.c; the chat that had it is gone).  Everything in DeviOS runs as root:
 * this keeps ordinary programs from reading the clipboard by accident, it is no wall against a hostile one (a program that
 * may be hostile is fenced: wl_fence.h). */

#define CLIP_MIMES 32
struct wsrc {
    int n; char *mime[CLIP_MIMES];
    uint32_t acts, act;                                   /* dnd (wl_dnd.h): its set_actions; the action agreed on now */
    int acts_set, dnd, accepted;                          /* it said set_actions; it was used for a drag; the target accepted a type */
    struct wlo *doff;                                     /* the drag's offer that reads from it now, 0 */
};
static struct wlo *clip_src;                              /* the wl_data_source that owns the selection */
static struct wlo *dd_list;                               /* every wl_data_device (o->next) */

static struct wlo *dc_list;                               /* every ext_data_control_device (o->next) */
static const struct wli I_dcsource;
static void offer_receive(struct wlo *o, struct wla *a)
{
    if (lock_is_on) return;                               /* the lock: an empty pipe */
    if (!clip_src || clip_src->uid != (uint32_t)(uintptr_t)o->data) return;
    if (o->c->fenced && clip_src->c != o->c && !fence_paste(o->c)) return;     /* nobody pasted: it reads nothing (wl_fence.h) */
    post(clip_src->c, clip_src->id, clip_src->ifc == &I_dcsource ? 0 : 1, "sh", a[0].s, a[1].f);       /* send */
    flush(clip_src->c);                                   /* our copy of the pipe closes after the dispatch */
}
static void src_cancel(struct wlo *o)
{
    post(o->c, o->id, o->ifc == &I_dcsource ? 1 : 2, "");
    flush(o->c);
}
static void d_offer(struct wlc *c, struct wlo *o, int op, struct wla *a)
{
    (void)c;
    if (op == 2) obj_destroy(o);
    else if (op == 1) offer_receive(o, a);                /* accept, finish, set_actions: drags only */
}
static void d_dcoffer(struct wlc *c, struct wlo *o, int op, struct wla *a)
{
    (void)c;
    if (op == 1) obj_destroy(o);
    else offer_receive(o, a);
}
static const char *const r_offer[] = { "u?s", "sh", "", "", "uu" };
static const struct wli I_offer = { "wl_data_offer", N(r_offer), r_offer, d_offer, 0 };

static const char *const r_dcoffer[] = { "sh", "" };
static const struct wli I_dcoffer = { "ext_data_control_offer_v1", N(r_dcoffer), r_dcoffer, d_dcoffer, 0 };

static void clip_offer(struct wlo *d, const struct wli *ifc, int ev)      /* the selection, to one device; ev: its event */
{
    struct wlc *c = d->c;
    struct wsrc *s = clip_src ? clip_src->data : 0;
    if (lock_is_on) return;                               /* the lock: told when the lock opens (wl_unlock) */
    struct wlo *n = s && s->n ? obj_new_srv(c, ifc, d->ver, (void *)(uintptr_t)clip_src->uid) : 0;
    if (n) {
        post(c, d->id, 0, "n", n->id);
        for (int i = 0; i < s->n; i++) post(c, n->id, 0, "s", s->mime[i]);
    }
    post(c, d->id, ev, "o", n ? n->id : 0u);
}
static void clip_tell(struct wlc *c)                      /* to a client that has the focus */
{
    for (struct wlo *d = dd_list; d; d = d->next) if (d->c == c) clip_offer(d, &I_offer, 5);
}
static void clip_changed(void)
{
    if (kbd_focus) { clip_tell(kbd_focus->o->c); flush(kbd_focus->o->c); }
    for (struct wlo *d = dc_list; d; d = d->next) { clip_offer(d, &I_dcoffer, 1); flush(d->c); }
}
/* the lock: the lock is open: who has the clipboard's say hears of what was copied last */
void wl_unlock(void) { clip_changed(); }

static void clip_set(struct wlo *src)
{
    struct wlo *old = clip_src;
    if (src == old) return;
    clip_src = src;
    if (old) src_cancel(old);
    clip_changed();
}

static void d_ddm(struct wlc *c, struct wlo *o, int op, struct wla *a)
{
    if (op == 0) {
        struct wsrc *s = kzalloc(sizeof *s);
        if (!s) { wl_error(c, 1, 2, "out of memory"); return; }
        if (!obj_new(c, a[0].u, &I_dsource, o->ver, s)) kmfree(s);
        return;
    }
    struct wlo *d = obj_new(c, a[0].u, &I_ddevice, o->ver, 0);
    if (!d) return;
    d->next = dd_list;
    dd_list = d;
    if (kbd_focus && kbd_focus->o->c == c && clip_src) clip_tell(c);
}
static void d_dsource(struct wlc *c, struct wlo *o, int op, struct wla *a)
{
    struct wsrc *s = o->data;
    if (op == 1) { obj_destroy(o); return; }
    if (op == 2) {                                        /* set_actions (dnd) */
        if (a[0].u & ~7u) { wl_error(c, o->id, 0, "invalid action mask"); return; }
        s->acts = a[0].u;
        s->acts_set = 1;
        return;
    }
    if (op || s->n >= CLIP_MIMES || strlen(a[0].s) > 255) return;
    size_t n = strlen(a[0].s) + 1;
    if (!(s->mime[s->n] = kmalloc(n))) return;
    memcpy(s->mime[s->n++], a[0].s, n);
}
static void x_dsource(struct wlo *o)
{
    struct wsrc *s = o->data;
    dnd_source_gone(o);
    if (clip_src == o) {
        clip_src = 0;
        clip_changed();
    }
    for (int i = 0; s && i < s->n; i++) kmfree(s->mime[i]);
    kmfree(s);
    o->data = 0;
}
static void x_ddevice(struct wlo *o) { list_unlink(&dd_list, o); dnd_device_gone(o); }
static void d_ddevice(struct wlc *c, struct wlo *o, int op, struct wla *a)
{
    if (op == 2) { obj_destroy(o); return; }
    if (a[0].o && a[0].o->ifc != &I_dsource) { wl_error(c, o->id, 0, "not a data source"); return; }
    if (op == 0) { dnd_start(c, o, a); return; }          /* start_drag (wl_dnd.h) */
    if (!kbd_focus || kbd_focus->o->c != c || (a[0].o && ((struct wsrc *)a[0].o->data)->dnd)) {
        /* set_selection: only from the program in use, and not with a source a drag had */
        if (a[0].o) post(c, a[0].o->id, 2, "");
        return;
    }
    clip_set(a[0].o);
}

/* ------------------------------------------------------------ ext-data-control */
static int client_is(int pid, const char *prog)           /* asked once for each client: a later exec changes nothing */
{
    char l[32], b[64];
    if (pid <= 0) return 0;
    ksnprintf(l, sizeof l, "/proc/%d/exe", pid);
    long n = dv_syscall(89, (long)l, (long)b, sizeof b, 0, 0, 0);      /* readlink: an error with a linux.ko before it,
                                                           * and for a program that started under one */
    return n == (long)strlen(prog) && !memcmp(b, prog, (size_t)n);
}
static void d_dcsource(struct wlc *c, struct wlo *o, int op, struct wla *a) { d_dsource(c, o, op, a); }   /* offer, destroy: the same */
static const char *const r_dcsource[] = { "s", "" };
static const struct wli I_dcsource = { "ext_data_control_source_v1", N(r_dcsource), r_dcsource, d_dcsource, x_dsource };
static void x_dcdevice(struct wlo *o) { list_unlink(&dc_list, o); }
static void d_dcdevice(struct wlc *c, struct wlo *o, int op, struct wla *a)
{
    if (op == 1) { obj_destroy(o); return; }
    if (a[0].o && a[0].o->ifc != &I_dcsource) { wl_error(c, o->id, 0, "not a data control source"); return; }
    if (op == 0 && lock_is_on) { if (a[0].o) src_cancel(a[0].o); }      /* the lock */
    else if (op == 0) clip_set(a[0].o);
    else if (a[0].o) src_cancel(a[0].o);                  /* set_primary_selection: there is none */
}
static const char *const r_dcdevice[] = { "?o", "", "?o" };
static const struct wli I_dcdevice = { "ext_data_control_device_v1", N(r_dcdevice), r_dcdevice, d_dcdevice, x_dcdevice };
static void d_dcmgr(struct wlc *c, struct wlo *o, int op, struct wla *a)
{
    if (op == 2) { obj_destroy(o); return; }
    if (op == 0) {
        struct wsrc *s = kzalloc(sizeof *s);
        if (!s) { wl_error(c, 1, 2, "out of memory"); return; }
        if (!obj_new(c, a[0].u, &I_dcsource, o->ver, s)) kmfree(s);
        return;
    }
    struct wlo *d = obj_new(c, a[0].u, &I_dcdevice, o->ver, 0);
    if (!d) return;
    d->next = dc_list;
    dc_list = d;
    clip_offer(d, &I_dcoffer, 1);                         /* what is there now */
}
static const char *const r_dcmgr[] = { "n", "no", "" };
const struct wli I_dcmgr = { "ext_data_control_manager_v1", N(r_dcmgr), r_dcmgr, d_dcmgr, 0 };

/* ------------------------------------------------------------ dv_screen_v1, for dv-builder
 * It takes the picture of the screen itself (/dev/fb) and asks here for what it cannot do or know:
 *   away (1), back (2)   its own windows are not drawn for a moment; back by itself when the object goes
 *   front (0) -> front (event 0: x y w h, title)   the topmost window on the screen but its own, title bar included.
 *       w 0: there is none, or what is on top is the stand-in of a program that is being restarted.
 *   clear (3: x y w h in its window) -> clear (event 1: 1 or 0)   for the last half second its window had the focus and stood
 *       still, and nothing lay over that part, no popup or notice either (wm.c, wm_was_clear).  To be asked at the click on
 *       a card, before it counts: the owner must have been able to read the card.  The click that brings the window to the
 *       front gets 0, however long the button is held.
 * (The session's own list has only the windows of DeviOS's apps.) */
static void scr_show(struct wlc *c, int on)               /* the windows of this client's program: they are on another connection */
{
    for (int i = 0; i < WL_TOPS; i++) {
        struct ui_window *w = tops[i].used && tops[i].o && tops[i].o->c->pid == c->pid && tops[i].win ? wm_win(tops[i].win) : 0;
        if (w && w->L && !w->minimized) wm_layer_show(w->L, on);
    }
}
static void d_scr(struct wlc *c, struct wlo *o, int op, struct wla *a)
{
    struct ui_window *top = 0, *w;
    struct ui_rect r = { 0, 0, 0, 0 };
    if (op == 3) {
        struct wtop *t = (w = wm_focused()) ? top_of_win(wm_handle(w)) : 0;
        post(c, o->id, 1, "i", t && t->o && t->o->c->pid == c->pid &&
                               wm_was_clear(w, (int)a[0].u, (int)a[1].u, (int)a[2].u, (int)a[3].u));
        return;
    }
    if (op) { scr_show(c, op == 2); return; }
    for (int i = 0; (w = wm_win_by_index(i)); i++) {
        struct wtop *t = top_of_win(wm_handle(w));
        if (w->minimized || !w->L || !w->L->visible || (t && t->o && t->o->c->pid == c->pid)) continue;
        if (!top || wm_z_index(w) > wm_z_index(top)) top = w;
    }
    if (lock_is_on) top = 0;                              /* the lock: nobody asks what is behind the lock */
    if (top && !top->ghost) wm_frame_rect(top, &r);
    post(c, o->id, 0, "iiiis", r.x, r.y, r.w, r.h, r.w ? top->title : "");
}
static void x_scr(struct wlo *o) { scr_show(o->c, 1); }
static const char *const r_scr[] = { "", "", "", "iiii" };
const struct wli I_scr = { "dv_screen_v1", N(r_scr), r_scr, d_scr, x_scr };
