/* wl_clip.h -- the clipboard between Wayland clients
 * (wl_data_device's selection; drags are still cancelled at once).
 *
 * Part of wl_server.c, which includes it once (see wl_input.h).  The server
 * keeps no data: a paste hands the reader's pipe to the program that copied,
 * so what was copied goes away with that program.  An offer names its source
 * by uid; reading one whose source is gone gives an empty pipe.
 * DeviOS's own programs use it too (user/libdvui/ui_clip.c).
 *
 * ext_data_control_manager_v1, the same clipboard for a program that has no window here and so never the
 * focus: the chat panel (a kernel-made window).  It reads the clipboard at any time, so it is offered to dv-chat alone,
 * by the file the client runs (/proc/PID/exe), looked at once, when it connects.  Everything in DeviOS runs as root:
 * this keeps ordinary programs from reading the clipboard by accident, it is no wall against a hostile one. */

#define CLIP_MIMES 32
struct wsrc { int n; char *mime[CLIP_MIMES]; };
static struct wlo *clip_src;                              /* the wl_data_source that owns the selection */
static struct wlo *dd_list;                               /* every wl_data_device (o->next) */

static struct wlo *dc_list;                               /* every ext_data_control_device (o->next) */
static const struct wli I_dcsource;
static void offer_receive(struct wlo *o, struct wla *a)
{
    if (!clip_src || clip_src->uid != (uint32_t)(uintptr_t)o->data) return;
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
    (void)c;
    struct wsrc *s = o->data;
    if (op == 1) { obj_destroy(o); return; }
    if (op || s->n >= CLIP_MIMES || strlen(a[0].s) > 255) return;
    size_t n = strlen(a[0].s) + 1;
    if (!(s->mime[s->n] = kmalloc(n))) return;
    memcpy(s->mime[s->n++], a[0].s, n);
}
static void x_dsource(struct wlo *o)
{
    struct wsrc *s = o->data;
    if (clip_src == o) {
        clip_src = 0;
        clip_changed();
    }
    for (int i = 0; s && i < s->n; i++) kmfree(s->mime[i]);
    kmfree(s);
    o->data = 0;
}
static void x_ddevice(struct wlo *o) { list_unlink(&dd_list, o); }
static void d_ddevice(struct wlc *c, struct wlo *o, int op, struct wla *a)
{
    if (op == 2) { obj_destroy(o); return; }
    if (a[0].o && a[0].o->ifc != &I_dsource) { wl_error(c, o->id, 0, "not a data source"); return; }
    if (op == 0) { if (a[0].o) post(c, a[0].o->id, 2, ""); return; }   /* start_drag: cancelled */
    if (!kbd_focus || kbd_focus->o->c != c) {             /* set_selection: only from the program in use */
        if (a[0].o) post(c, a[0].o->id, 2, "");
        return;
    }
    clip_set(a[0].o);
}

/* ------------------------------------------------------------ ext-data-control */
static int clip_may_control(int pid)                      /* asked once for each client: a later exec changes nothing */
{
    static const char chat[] = "/usr/bin/dv-chat";
    char l[32], b[64];
    if (pid <= 0) return 0;
    ksnprintf(l, sizeof l, "/proc/%d/exe", pid);
    long n = dv_syscall(89, (long)l, (long)b, sizeof b, 0, 0, 0);      /* readlink: an error with a linux.ko before it,
                                                           * and for a program that started under one */
    return n == (long)sizeof chat - 1 && !memcmp(b, chat, sizeof chat - 1);
}
static void d_dcsource(struct wlc *c, struct wlo *o, int op, struct wla *a) { d_dsource(c, o, op, a); }   /* offer, destroy: the same */
static const char *const r_dcsource[] = { "s", "" };
static const struct wli I_dcsource = { "ext_data_control_source_v1", N(r_dcsource), r_dcsource, d_dcsource, x_dsource };
static void x_dcdevice(struct wlo *o) { list_unlink(&dc_list, o); }
static void d_dcdevice(struct wlc *c, struct wlo *o, int op, struct wla *a)
{
    if (op == 1) { obj_destroy(o); return; }
    if (a[0].o && a[0].o->ifc != &I_dcsource) { wl_error(c, o->id, 0, "not a data control source"); return; }
    if (op == 0) clip_set(a[0].o);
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

/* ------------------------------------------------------------ dv_chat_v1 , for the same one client
 * front (request 0) -> front (event 0: x y w h, title): the topmost window on the screen but the chat's own, title bar
 * included.  The chat offers its picture alone.  w 0: there is none, or what is on top is the stand-in of a program
 * that is being restarted.  (The session's own list has only the windows of DeviOS's apps.) */
static void d_chat(struct wlc *c, struct wlo *o, int op, struct wla *a)
{
    (void)op; (void)a;
    struct ui_window *top = 0, *w;
    struct ui_rect r = { 0, 0, 0, 0 };
    for (int i = 0; (w = wm_win_by_index(i)); i++) {
        if (w->minimized || !w->L || !w->L->visible || !strcmp(comp_win_app(w), "chatbubble")) continue;
        if (!top || wm_z_index(w) > wm_z_index(top)) top = w;
    }
    if (top && !top->ghost) wm_frame_rect(top, &r);
    post(c, o->id, 0, "iiiis", r.x, r.y, r.w, r.h, r.w ? top->title : "");
}
static const char *const r_chat[] = { "" };
const struct wli I_chat = { "dv_chat_v1", N(r_chat), r_chat, d_chat, 0 };
